#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "caps.h"
#include "lock.h"
#include "string.h"
#include "print.h"
#include "cpu.h"
#include "tsc.h"

/* What ps, top and /proc show of threads and CPUs. */

/* Write `value` right-aligned in `width` characters at `out` (no '\0'). */
static void write_number(char *out, int width, int value) {
    char digits[12];
    int n = 0;
    unsigned v = value < 0 ? 0 : (unsigned)value;
    do digits[n++] = (char)('0' + v % 10); while ((v /= 10) && n < 11);
    for (int i = 0; i < width; i++) out[i] = i < width - n ? ' ' : digits[width - 1 - i];
}

void thread_list(void) {
    /* Padded by hand to the width of "running on CPU N": kprintf has no %-16s. */
    static const char *names[] = { "ready on CPU ", "running on CPU ", "sleeping        ",
                                   "blocked         ", "dead            ", "new             " };
    lock_acquire(&threads_lock);        /* keep the list still while we walk it */
    kprintf("  id  parent group  state                 CPU time  priority    memory  name\n");
    struct thread *t = threads_first;
    do {
        uint64_t ms = tsc_to_us(t->run_tsc + running_for(t)) / 1000;
        /* Memory: the pages mapped in a program's address space now (pages
           fork shares count for each). Kernel threads have none of their own. */
        char mem[16] = "        -";
        if (t->address_space) {
            uint64_t kib = t->resident_pages * 4;
            char digits[20];
            int n = 0;
            do digits[n++] = (char)('0' + kib % 10); while ((kib /= 10) && n < 12);
            int at = 0;
            for (int pad = 5 - n; pad > 0; pad--) mem[at++] = ' ';
            while (n > 0) mem[at++] = digits[--n];
            memcpy(mem + at, " KiB", 5);
        }
        /* Parent and group: "-" for kernel threads and what the shell started. */
        char family[16] = "     -     -";
        if (t->parent_id > 0) write_number(family, 6, t->parent_id);
        if (t->address_space) write_number(family + 6, 6, t->group);
        if (t->state == THREAD_RUNNING || t->state == THREAD_READY) {
            kprintf("  %2d  %s  %s%d%s  %6lu ms  nice %3d  %s  %s\n", t->id, family, names[t->state],
                    t->cpu, t->state == THREAD_READY ? "  " : "", ms, t->nice, mem, t->name);
        } else {
            kprintf("  %2d  %s  %s  %6lu ms  nice %3d  %s  %s\n", t->id, family, names[t->state], ms,
                    t->nice, mem, t->name);
        }
        t = t->next;
    } while (t != threads_first);
    lock_release(&threads_lock);
}

void thread_list_canaries(void) {
    lock_acquire(&threads_lock);
    struct thread *t = threads_first;
    do {
        if (t->state != THREAD_DEAD) {
            kprintf("  %2d  %016lx  %s\n", t->id, t->stack_canary, t->name);
        }
        t = t->next;
    } while (t != threads_first);
    lock_release(&threads_lock);
    for (int i = 0; i < cpu_count; i++) {      /* idle threads are not in the list */
        kprintf("  --  %016lx  idle (CPU %d)\n", cpus[i].idle->stack_canary, i);
    }
}

void thread_running_on(int cpu, char *name) {
    lock_acquire(&cpus[cpu].queue.lock);    /* so the thread cannot end while we copy */
    struct thread *t = cpus[cpu].current;
    const char *from = t ? t->name : "-";
    size_t length = strlen(from);
    memcpy(name, from, length + 1);     /* names are at most 15 characters */
    lock_release(&cpus[cpu].queue.lock);
}

/* ---- For top --------------------------------------------------------------- */

/* Time since `t` last got its CPU, if it is running now. */
uint64_t running_for(const struct thread *t) {
    if (t->state != THREAD_RUNNING) return 0;
    const struct cpu *c = &cpus[t->cpu];
    uint64_t since = __atomic_load_n(&c->switch_tsc, __ATOMIC_RELAXED);
    if (c->current != t) return 0;
    uint64_t now = tsc_now();
    return now > since ? now - since : 0;
}

int thread_snapshot(struct thread_info *out, int max) {
    int n = 0;
    lock_acquire(&threads_lock);
    struct thread *t = threads_first;
    do {
        if (t->state != THREAD_DEAD && n < max) {
            struct thread_info *i = &out[n++];
            i->id = t->id;
            memcpy(i->name, t->name, sizeof(i->name));
            i->state = t->state;
            i->cpu = t->cpu;
            i->nice = t->nice;
            i->run_tsc = t->run_tsc + running_for(t);
            i->parent = t->parent_id;
            i->group = t->address_space ? t->group : 0;
            i->program = t->address_space != 0;
            const struct thread *p = thread_process(t);
            i->process = p->id;
            i->uid = p->euid;
            i->caps = caps_of(p);
            i->caps_limit = caps_limit_of(p);
            i->denied = p->denied;
            i->pages = t->address_space ? p->resident_pages : 0;
            i->switches = t->switches;
            i->preempted = t->preempted;
            i->loans = t->loans;
            i->policy = t->policy;
            i->reserve = t->reserve;
            i->limit = (int)p->limit.percent;
            i->throttled = t->throttled;
            i->wait_tsc = t->wait_tsc;
            i->worst_wait_tsc = t->worst_wait_tsc;
        }
        t = t->next;
    } while (t != threads_first);
    lock_release(&threads_lock);
    return n;
}

uint64_t cpu_idle_tsc(int cpu) {
    struct cpu *c = &cpus[cpu];
    uint64_t flags = interrupts_off();
    spin_lock(&c->queue.lock);
    uint64_t idle = c->idle_tsc;
    if (c->current == c->idle) idle += tsc_now() - c->switch_tsc;
    spin_unlock(&c->queue.lock);
    interrupts_restore(flags);
    return idle;
}

void thread_cpu_stats(struct cpu_sched_stats *out) {
    memset(out, 0, (size_t)cpu_count * sizeof(*out));
    lock_acquire(&threads_lock);
    struct thread *t = threads_first;
    do {
        /* Without its queue's lock: it may move meanwhile, but not vanish. */
        struct cpu_sched_stats *s = &out[__atomic_load_n(&t->cpu, __ATOMIC_RELAXED)];
        switch (t->state) {
        case THREAD_READY:    s->ready++; break;
        case THREAD_RUNNING:  s->running = 1; break;
        case THREAD_SLEEPING: s->sleeping++; break;
        case THREAD_BLOCKED:  s->blocked++; break;
        case THREAD_DEAD: case THREAD_NEW: break;
        }
        t = t->next;
    } while (t != threads_first);
    lock_release(&threads_lock);
    for (int i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        struct cpu_sched_stats *s = &out[i];
        if (c->idle == NULL) continue;              /* it never started */
        s->idle_tsc = cpu_idle_tsc(i);
        s->total_tsc = tsc_now() - c->start_tsc;
        if (s->idle_tsc > s->total_tsc) s->idle_tsc = s->total_tsc;
        lock_acquire(&c->queue.lock);
        s->reserved = __atomic_load_n(&c->reserved, __ATOMIC_RELAXED) / (RESERVE_WHOLE / 100);
        s->switches = c->switches;
        s->preempted = c->preempted;
        s->waits = c->waits;
        s->wait_tsc = c->wait_tsc;
        s->worst_wait_tsc = c->worst_wait_tsc;
        lock_release(&c->queue.lock);
    }
}

uint64_t cpu_take_recent_wait(int cpu) {
    struct cpu *c = &cpus[cpu];
    lock_acquire(&c->queue.lock);
    uint64_t wait = c->recent_wait_tsc;
    c->recent_wait_tsc = 0;
    lock_release(&c->queue.lock);
    return wait;
}
