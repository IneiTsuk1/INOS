#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "random.h"
#include "caps.h"
#include "lock.h"
#include "heap.h"
#include "string.h"
#include "vmm.h"
#include "cpu.h"
#include "kstack.h"
#include "tlb.h"
#include "syscall.h"
#include "trace.h"
#include "tsc.h"
#include "process.h"
#include "mmap.h"
#include "inos/errno.h"

/* Threads from their beginning to their end: the list of all of them, making
   them, ending them, and freeing what is left. */

struct lock threads_lock;
LOCK_STATS(threads, &threads_lock, "threads");
struct thread *threads_first;
static struct thread *last;     /* the newest thread in the list */
int threads_next_id;
static bool started;            /* has threads_init run? */

#define ALL_CPUS (~(uint64_t)0)

/* Threads by id, for the calls that name one (kill, signals, wait, nice):
   a hash table of chains, so they need not walk the whole ring. Changed
   with threads_lock held, as the ring is. Ids are never reused. */
#define ID_BUCKETS 256
static struct thread *by_id[ID_BUCKETS];

static void id_insert(struct thread *t) {
    struct thread **bucket = &by_id[(unsigned)t->id % ID_BUCKETS];
    t->id_next = *bucket;
    *bucket = t;
}

static void id_remove(struct thread *t) {
    for (struct thread **link = &by_id[(unsigned)t->id % ID_BUCKETS]; *link; link = &(*link)->id_next) {
        if (*link == t) {
            *link = t->id_next;
            return;
        }
    }
}

/* The thread with this id, dead or alive, or NULL. With threads_lock held. */
struct thread *find_locked(int id) {
    if (id < 0) return NULL;
    for (struct thread *t = by_id[(unsigned)id % ID_BUCKETS]; t; t = t->id_next) {
        if (t->id == id) return t;
    }
    return NULL;
}

/* Ended threads not yet freed. The idle threads free them, but a CPU that is
   never idle never gets there: whoever makes a new thread then does it. */
#define MAX_UNREAPED 8
static int unreaped;

void mark_dead(struct thread *t) {       /* its queue is locked */
    t->state = THREAD_DEAD;
    drop_reservation(t);
    __atomic_add_fetch(&unreaped, 1, __ATOMIC_RELAXED);
}

struct thread *thread_current(void) {
    /* kprintf asks before GS is set up: don't read through it then. */
    if (!started) return NULL;
    /* Interrupts off between the two reads: if the timer moved this thread
       to another CPU in between, we would read that CPU's thread. */
    uint64_t flags = interrupts_off();
    struct thread *t = cpu_current()->current;
    interrupts_restore(flags);
    return t;
}

struct thread *process_current(void) {
    struct thread *t = thread_current();
    return t ? thread_process(t) : NULL;
}

/* ---- Creating threads --------------------------------------------------- */

/* Every new thread starts here, on its own stack. */
static void thread_entry(void) {
    /* We arrive from schedule(), holding this CPU's queue lock with
       interrupts off: the old thread's switch is done, so let it go. */
    finish_move();
    spin_unlock(&cpu_current()->queue.lock);
    __asm__ volatile ("sti");
    struct thread *t = thread_current();
    t->entry(t->arg);
    thread_exit();
}

/* Make a thread record and stack. Not in the list yet, and no id. */
static struct thread *new_thread(const char *name, void (*entry)(void *), void *arg) {
    struct thread *t = kmalloc(sizeof(struct thread));
    void *stack = kstack_alloc(name);       /* not kmalloc: it has a guard page (step 40) */
    if (t == NULL || stack == NULL) {
        kfree(t);
        kstack_free(stack);
        return NULL;
    }
    memset(t, 0, sizeof(*t));
    size_t length = strlen(name);
    if (length > sizeof(t->name) - 1) length = sizeof(t->name) - 1;
    memcpy(t->name, name, length);
    t->entry = entry;
    t->arg = arg;
    t->stack = stack;
    t->cpu = cpu_current()->index;
    t->affinity = ALL_CPUS;
    t->lent_rank = RANK_NONE;
    t->stack_canary = random_u64() & ~0xFFull;   /* its own secret (step 40), as canary_new makes them */

    /* Build the stack so that switch_context's pops and ret "return" into
       thread_entry. From the top down: a fake return address (never used),
       the address of thread_entry, then 6 zeroed saved registers. */
    uint64_t *sp = (uint64_t *)((uint8_t *)stack + STACK_SIZE);
    *--sp = 0;
    *--sp = (uint64_t)thread_entry;
    for (int i = 0; i < 6; i++) *--sp = 0;     /* rbx, rbp, r12-r15 */
    t->rsp = (uint64_t)sp;
    return t;
}

/* A thread record for the code that is running right now. */
static struct thread *thread_for_running_code(const char *name, int id) {
    struct thread *t = kmalloc(sizeof(struct thread));
    memset(t, 0, sizeof(*t));
    t->id = id;
    memcpy(t->name, name, strlen(name) + 1);
    t->state = THREAD_RUNNING;
    t->cpu = cpu_current()->index;
    t->affinity = ALL_CPUS;
    t->lent_rank = RANK_NONE;
    /* Its functions already put the CPU's canary on the stack: keep it. */
    t->stack_canary = cpu_current()->stack_canary;
    return t;
}

void threads_init(void) {
    struct cpu *c = cpu_current();
    struct thread *t = thread_for_running_code("main", threads_next_id++);
    t->next = t;                /* a list (ring) of one */
    threads_first = last = t;
    id_insert(t);
    /* No stack to set up: main already runs on one (kstack_main). */

    /* Each CPU has its own idle thread, in no queue: no other CPU may run it. */
    c->idle = new_thread("idle", idle_main, NULL);
    c->idle->id = -1;
    c->slice_left = TIME_SLICE;
    c->start_tsc = c->switch_tsc = c->charge_tsc = tsc_now();
    c->current = t;             /* from now on, the scheduler is working */
    started = true;
}

void threads_run_ap(void) {
    /* The code running now (ap_main, on the stack smp_init gave this CPU)
       becomes this CPU's idle thread. Its stack is the CPU's, not ours to free. */
    struct cpu *c = cpu_current();
    struct thread *t = thread_for_running_code("idle", -1);
    c->idle = t;
    c->slice_left = TIME_SLICE;
    c->start_tsc = c->switch_tsc = c->charge_tsc = tsc_now();
    c->current = t;
    idle_main(NULL);
    __builtin_unreachable();
}

struct thread *thread_create_paused(const char *name, void (*entry)(void *), void *arg) {
    if (__atomic_load_n(&unreaped, __ATOMIC_RELAXED) >= MAX_UNREAPED) thread_reap();
    struct thread *t = new_thread(name, entry, arg);
    if (t == NULL) return NULL;
    t->state = THREAD_NEW;      /* in the list, but in no queue: nobody runs it */
    lock_acquire(&threads_lock);
    t->id = threads_next_id++;
    t->next = last->next;       /* add it after the newest thread */
    last->next = t;
    last = t;
    id_insert(t);
    lock_release(&threads_lock);
    return t;
}

struct thread *thread_create_member(void (*entry)(void *), void *arg) {
    struct thread *me = thread_current();
    struct thread *p = thread_process(me);
    struct thread *t = thread_create_paused(p->name, entry, arg);
    if (t == NULL) return NULL;
    /* What the thread runs on: its process's address space (the same
       CR3 and PCID), and a few things it starts with from its creator. */
    t->address_space = p->address_space;
    t->pcid = p->pcid;
    t->group = p->group;
    t->sid = p->sid;
    t->parent_id = p->parent_id;
    caps_inherit(p, t);
    t->prints_for = p->prints_for;
    t->affinity = me->affinity;
    t->nice = me->nice;
    thread_inherit_sched(t, me);
    t->signal_mask = me->signal_mask;           /* POSIX: the creator's mask */
    t->times = p->times;
    cpu_times_get(t->times);
    /* Join the process under the threads lock, which thread_kill_members
       holds while it ends them: either it sees this thread, or we see
       that the process is ending and give the thread up. */
    lock_acquire(&threads_lock);
    t->owner = p;
    __atomic_add_fetch(&p->extra_threads, 1, __ATOMIC_SEQ_CST);
    bool ending = p->threads_ending || p->kill_pending || p->state == THREAD_DEAD;
    lock_release(&threads_lock);
    if (ending) {
        thread_discard(t);                      /* the idle thread frees it */
        return NULL;
    }
    return t;
}

void thread_resume(struct thread *t) {
    /* A new thread has no cache to go back to: put it on the CPU with
       the least to do. That is the first half of load balancing. */
    /* A NEW thread is in no queue, so no CPU can steal it: only we
       change its cpu, and we can read it without a lock. */
    int from = t->cpu;
    int to = least_busy_cpu(usable_cpus(t));
    lock_pair(from, to);
    if (t->state == THREAD_NEW && t->cpu == from) {
        t->cpu = to;
        make_ready(t);
    }
    unlock_pair(from, to);
}

void thread_discard(struct thread *t) {
    struct run_queue *q = lock_home(t);
    if (t->state == THREAD_NEW) mark_dead(t);
    lock_release(&q->lock);
}

int thread_create(const char *name, void (*entry)(void *), void *arg) {
    struct thread *t = thread_create_paused(name, entry, arg);
    if (t == NULL) return -1;
    int id = t->id;             /* read it before the thread can run */
    thread_resume(t);
    return id;
}

struct thread *thread_next_member(struct thread *p, struct thread *t) {
    if (t == NULL) return p;
    if (__atomic_load_n(&p->extra_threads, __ATOMIC_SEQ_CST) == 0) return NULL;
    for (t = t->next; t != p; t = t->next) if (t->owner == p) return t;
    return NULL;
}

int64_t thread_with(int id, int64_t (*look)(struct thread *t, void *arg), void *arg) {
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    int64_t result = t && t->state != THREAD_DEAD ? look(t, arg) : -ESRCH;
    lock_release(&threads_lock);
    return result;
}

/* ---- Ending threads ----------------------------------------------------- */

/* Free the stacks and records of finished threads. */
void thread_reap(void) {
    struct thread *dead = NULL;
    lock_acquire(&threads_lock);
    struct thread *prev = threads_first;        /* first is main, which never ends */
    struct thread *t = threads_first->next;
    while (t != threads_first) {
        struct thread *following = t->next;
        bool is_dead = false;
        /* A program's first thread stays until its other threads are
           freed: they use its address space, files and record. */
        if (t->state == THREAD_DEAD && !__atomic_load_n(&t->reclaim_busy, __ATOMIC_SEQ_CST) &&
            __atomic_load_n(&t->extra_threads, __ATOMIC_SEQ_CST) == 0) {
            /* thread_exit holds its CPU's queue lock until it has switched
               away, so once we get that lock it is off its CPU for good.
               (One whose pages are being taken waits for the next round.) */
            struct run_queue *q = lock_home(t);
            is_dead = t->state == THREAD_DEAD;
            lock_release(&q->lock);
        }
        if (is_dead) {
            prev->next = following;             /* unlink it from the list */
            if (last == t) last = prev;
            id_remove(t);
            __atomic_sub_fetch(&unreaped, 1, __ATOMIC_RELAXED);
            t->next = dead;                     /* and keep it for below */
            dead = t;
        } else {
            prev = t;
        }
        t = following;
    }
    lock_release(&threads_lock);

    while (dead) {
        struct thread *following = dead->next;
        syscall_put_borrowed(dead);             /* files a call it never ended was using */
        if (dead->owner == NULL) {              /* the process itself goes */
            if (dead->address_space) vmm_free_address_space(dead->address_space);
            if (dead->pcid) pcid_free(dead->pcid);  /* step 44 */
            syscall_close_all(dead);            /* files and sockets left open (step 51) */
            process_forget_children(dead);      /* its children's records */
            vm_forget(dead);                    /* its mmap regions */
            process_ended(dead->status);        /* ended before it ever ran (discarded) */
            kfree(dead->input);                 /* piped input it did not read */
            kfree(dead->trace);
        } else {
            /* One of a program's threads: its process may go now. */
            __atomic_sub_fetch(&dead->owner->extra_threads, 1, __ATOMIC_SEQ_CST);
        }
        cpu_times_put(dead->times);             /* never ran to its end */
        kfree(dead->start_frame);               /* NULL once it has run */
        kstack_free(dead->stack);
        kfree(dead);
        dead = following;
    }
}

void thread_exit(void) {
    struct thread *me = thread_current();
    /* A program's first thread ends: so do its other threads. */
    if (me->owner == NULL && __atomic_load_n(&me->extra_threads, __ATOMIC_SEQ_CST) > 0) {
        thread_kill_members(me);
    }
    trace_thread_ends(me);
    /* From here its address space is ours to change (vm_sync_all): count
       ourselves in, as a system call does, so swap leaves it alone. */
    __atomic_add_fetch(&me->in_syscall, 1, __ATOMIC_SEQ_CST);
    if (me->address_space) thread_reclaim_wait(me);
    /* Shared file mappings: write back what the program wrote, while its
       address space is still there and this thread can still sleep. */
    if (me->address_space && me->areas) vm_sync_all(me);
    /* Spawned by another program? Tell the parent (its wait wakes up). */
    int sig = thread_killed_by(me);
    if (sig) {                                  /* killed: 128 + the signal, as shells say */
        if (me->exit_code) *me->exit_code = 128 + sig;
        if (me->status) me->status->signal = sig;
    }
    if (me->group_exiting) {                    /* another thread called exit() */
        if (me->exit_code) *me->exit_code = me->group_exit_code;
        if (me->status) me->status->signal = 0;
    }
    {
        uint64_t flags = interrupts_off();      /* running_for reads this CPU */
        uint64_t run = me->run_tsc + running_for(me);
        interrupts_restore(flags);
        add_times(me, run);
    }
    /* Close its files before its parent hears of the end: who waited for it
       may count on its pipes, channels and names being gone. The idle thread
       does the rest, but on a busy machine that can take for ever. */
    syscall_put_borrowed(me);
    if (me->owner == NULL && me->address_space) syscall_close_all(me);
    struct child_status *status = me->status;
    me->status = NULL;
    if (status) status->pgid = me->group;
    process_ended(status);
    __asm__ volatile ("cli");
    spin_lock(&cpu_current()->queue.lock);
    mark_dead(cpu_current()->current);
    schedule();
    for (;;) __asm__ volatile ("hlt");   /* never reached: nobody runs a dead thread */
}

bool thread_exists(int id) {
    lock_acquire(&threads_lock);
    bool found = false;
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD) found = true;
    lock_release(&threads_lock);
    return found;
}

int threads_alive(void) {
    lock_acquire(&threads_lock);
    int count = 0;
    struct thread *t = threads_first;
    do {
        if (t->state != THREAD_DEAD) count++;
        t = t->next;
    } while (t != threads_first);
    lock_release(&threads_lock);
    return count;
}

void cpu_times_get(struct cpu_times *c) {
    if (c) __atomic_add_fetch(&c->refs, 1, __ATOMIC_ACQ_REL);
}

void cpu_times_put(struct cpu_times *c) {
    if (c && __atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(c);
}

/* A program has ended: add its times to its time command's total. */
void add_times(struct thread *t, uint64_t run) {
    struct cpu_times *c = t->times;
    if (c == NULL) return;
    t->times = NULL;
    __atomic_add_fetch(&c->run_tsc, run, __ATOMIC_RELAXED);
    __atomic_add_fetch(&c->sys_tsc, t->sys_tsc, __ATOMIC_RELAXED);
    __atomic_add_fetch(&c->programs, 1, __ATOMIC_RELEASE);
    cpu_times_put(c);
}

void thread_orphan(int id, int parent) {
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->parent_id == parent) t->parent_id = 0;
    lock_release(&threads_lock);
}
