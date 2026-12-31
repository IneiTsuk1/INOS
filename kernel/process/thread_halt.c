#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "lock.h"
#include "cpu.h"
#include "lapic.h"
#include "trace.h"
#include "tsc.h"

/* What makes a thread stand still on its way back to its program: a machine that
   goes to sleep, a stopped program, a debugger, a limit on CPU time. */

#define LIMIT_WINDOW_MS  100                    /* cpu_limit counts in tenths of a second */

/* Used more than cpu_limit allows? Wait. It holds nothing here and is in no
   system call, so nobody waits for it, and a kill ends it on the spot. In
   steps of a window: the limit may be lifted meanwhile. */
static void wait_for_limit(struct thread *me, struct thread *p) {
    uint64_t window = LIMIT_WINDOW_MS * tsc_per_ms;
    while (!me->kill_pending) {
        lock_acquire(&p->limit_lock);
        uint64_t wait = limit_wait(&p->limit, tsc_now(), window);
        lock_release(&p->limit_lock);
        if (wait == 0) break;
        me->throttled = true;
        thread_sleep_ns(tsc_to_us(wait < window ? wait : window) * 1000 + 1000);
    }
    me->throttled = false;
}

/* ---- While the machine sleeps -------------------------------------------- */

static volatile bool freezing;

/* As in thread_stop_self: with the lock that threads_freeze takes, so either we
   see that it is over, or it sees us. A kill ends us here on the spot. */
static void freeze_self(struct thread *me) {
    uint64_t flags;
    lock_my_queue(&flags);
    me->frozen = __atomic_load_n(&freezing, __ATOMIC_SEQ_CST);
    unlock_my_queue(flags);
    while (me->frozen && !me->kill_pending) thread_block();
    me->frozen = false;
}

void threads_freeze(bool freeze) {
    __atomic_store_n(&freezing, freeze, __ATOMIC_SEQ_CST);
    if (freeze) return;                         /* they see it within a time slice */
    lock_acquire(&threads_lock);
    struct thread *t = threads_first;
    do {
        struct run_queue *q = lock_home(t);
        if (t->frozen) {
            t->frozen = false;
            if (t->state == THREAD_BLOCKED) make_ready(t);
            else if (t->state != THREAD_DEAD) t->wakeup_pending = true;
        }
        lock_release(&q->lock);
        t = t->next;
    } while (t != threads_first);
    lock_release(&threads_lock);
}

bool threads_frozen(bool strict) {
    const struct thread *me = thread_current();
    bool all = true;
    lock_acquire(&threads_lock);
    struct thread *t = threads_first;
    do {
        struct run_queue *q = lock_home(t);
        bool runs = t->state == THREAD_READY || t->state == THREAD_RUNNING;
        bool halfway = t->state == THREAD_BLOCKED && !t->frozen && !t->interruptible && !t->reading_keyboard;
        if (t != me && t->address_space && (runs || (strict && halfway))) all = false;
        lock_release(&q->lock);
        t = t->next;
    } while (t != threads_first && all);
    lock_release(&threads_lock);
    return all;
}

/* Must t stand still? If its program is stopped (the first thread waits in
   thread_stop_self), or a debugger stopped it. */
static bool must_halt(const struct thread *t) {
    if (t->owner && __atomic_load_n(&t->owner->stopped, __ATOMIC_SEQ_CST)) return true;
    return trace_halts(t);
}

/* As in freeze_self: either we see that we may go on, or thread_members_go
   sees us. */
void thread_halt(void) {
    struct thread *me = thread_current();
    while (must_halt(me) && !me->kill_pending) {
        trace_step_ends(me);
        uint64_t flags;
        lock_my_queue(&flags);
        me->halted = must_halt(me);
        unlock_my_queue(flags);
        while (me->halted && !me->kill_pending) thread_block();
        me->halted = false;
    }
}

void thread_members_go(struct thread *p) {
    for (struct thread *t = p; t; t = thread_next_member(p, t)) {
        struct run_queue *q = lock_home(t);
        if (t->halted && !must_halt(t)) {
            t->halted = false;
            if (t->state == THREAD_BLOCKED) make_ready(t);
            else if (t->state != THREAD_DEAD) t->wakeup_pending = true;
        }
        lock_release(&q->lock);
    }
}

void thread_members_poke(struct thread *p) {
    for (struct thread *t = p; t; t = thread_next_member(p, t)) {
        struct run_queue *q = lock_home(t);
        if (t->state == THREAD_RUNNING && t != thread_current()) {
            lapic_send_ipi(cpus[t->cpu].lapic_id, IPI_VECTOR);
        }
        lock_release(&q->lock);
    }
}

bool thread_is_still(const struct thread *t) {
    if (t->state == THREAD_NEW || t->state == THREAD_DEAD) return true;
    if (t->state != THREAD_BLOCKED && t->state != THREAD_SLEEPING) return false;
    return t->halted || t->interruptible || t->reading_keyboard;
}

void thread_check_limits(void) {
    struct thread *me = thread_current();
    if (must_halt(me)) thread_halt();
    if (__atomic_load_n(&freezing, __ATOMIC_RELAXED)) freeze_self(me);
    struct thread *p = thread_process(me);
    if (p->limit.percent) wait_for_limit(me, p);
    const struct rlimit *most = &p->limits[RLIMIT_CPU];
    if (most->rlim_cur == RLIM_INFINITY || me->kill_pending) return;
    uint64_t seconds = tsc_to_us(__atomic_load_n(&p->process_tsc, __ATOMIC_RELAXED)) / 1000000;
    if (seconds < most->rlim_cur) return;
    if (seconds >= most->rlim_max) {
        thread_kill_signal(p->id, SIGKILL);
        return;
    }
    /* One warning for each second over the soft limit. Two threads that come
       here together: one of them sends it. */
    uint64_t due = seconds - most->rlim_cur + 1;
    uint64_t sent = __atomic_load_n(&p->cpu_warnings, __ATOMIC_RELAXED);
    if (sent < due && __atomic_compare_exchange_n(&p->cpu_warnings, &sent, due, false,
                                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        thread_signal(p->id, SIGXCPU);
    }
}
