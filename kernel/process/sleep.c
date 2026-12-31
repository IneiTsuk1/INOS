#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "lock.h"
#include "cpu.h"
#include "lapic.h"
#include "tsc.h"
#include "timer.h"

/* Threads that wait: for a time, for another thread to wake them, in a wait
   queue; and alarm(). */

static uint64_t now_tick;       /* the PIT's tick count */

/* The earliest alarm() of any thread, in PIT ticks (0: none), so the
   PIT's tick only walks the threads when one is due. Guarded by
   threads_lock. */
static uint64_t next_alarm_tick;

void thread_set_alarm(struct thread *t, uint64_t tick) {
    lock_acquire(&threads_lock);
    t->alarm_tick = tick;
    if (tick && (next_alarm_tick == 0 || tick < next_alarm_tick)) next_alarm_tick = tick;
    lock_release(&threads_lock);
}

void scheduler_tick(uint64_t now) {
    if (cpu_current()->current == NULL) return;    /* threads_init has not run yet */
    now_tick = now;
    /* Sleeping threads are woken by their own CPU's timer, on time
       (thread_wake_sleepers). Here only alarms remain. */
    spin_lock(&threads_lock);                       /* interrupts are already off */
    if (next_alarm_tick == 0 || now < next_alarm_tick) {
        spin_unlock(&threads_lock);
        return;
    }
    next_alarm_tick = 0;
    struct thread *t = threads_first;
    do {
        /* alarm(): SIGALRM is due. Only a handled (or blocked) SIGALRM
           waits in signals_pending; the default action ends the program
           on its way back to user mode (signal_deliver), so it is pending
           too. A thread asleep in pause() is woken for it. */
        if (t->alarm_tick && now >= t->alarm_tick && t->state != THREAD_DEAD) {
            t->alarm_tick = 0;
            struct run_queue *q = lock_home(t);
            if (thread_process(t)->signal_actions[SIGALRM].handler != SIG_IGN) {
                __atomic_or_fetch(&t->signals_pending, SIG_BIT(SIGALRM), __ATOMIC_SEQ_CST);
                if (t->interruptible && !(t->signal_mask & SIG_BIT(SIGALRM))) {
                    if (t->state == THREAD_BLOCKED) make_ready(t);
                    else t->wakeup_pending = true;
                }
            }
            lock_release(&q->lock);
        }
        if (t->alarm_tick && t->state != THREAD_DEAD &&
            (next_alarm_tick == 0 || t->alarm_tick < next_alarm_tick)) {
            next_alarm_tick = t->alarm_tick;        /* still to come */
        }
        t = t->next;
    } while (t != threads_first);
    spin_unlock(&threads_lock);
}

/* ---- Sleeping ------------------------------------------------------------ */

/* With q's lock held: put t in q's sleepers, soonest first. */
static void sleepers_add(struct run_queue *q, struct thread *t) {
    t->on_sleepers = true;
    struct thread **link = &q->sleepers;
    while (*link && (*link)->wake_tsc <= t->wake_tsc) link = &(*link)->sleep_next;
    t->sleep_next = *link;
    *link = t;
    q->next_wake_tsc = q->sleepers->wake_tsc;
}

/* With q's lock held: take t out of q's sleepers, if it is there. */
void sleepers_remove(struct run_queue *q, struct thread *t) {
    if (!t->on_sleepers) return;
    t->on_sleepers = false;
    for (struct thread **link = &q->sleepers; *link; link = &(*link)->sleep_next) {
        if (*link == t) {
            *link = t->sleep_next;
            t->sleep_next = NULL;
            break;
        }
    }
    q->next_wake_tsc = q->sleepers ? q->sleepers->wake_tsc : 0;
}

/* From this CPU's timer interrupt: wake every sleeper here that is due. */
void thread_wake_sleepers(uint64_t now) {
    struct cpu *c = cpu_current();
    if (c->current == NULL) return;
    spin_lock(&c->queue.lock);                      /* interrupts are already off */
    while (c->queue.sleepers && c->queue.sleepers->wake_tsc <= now) {
        struct thread *t = c->queue.sleepers;
        c->queue.sleepers = t->sleep_next;
        t->sleep_next = NULL;
        t->on_sleepers = false;
        if (t->state == THREAD_SLEEPING) {
            make_ready(t);
            c->sleep_wakes++;
        } else if (t->state == THREAD_BLOCKED) {    /* thread_block_timeout: time is up */
            t->timed_out = true;
            make_ready(t);
        }
    }
    c->queue.next_wake_tsc = c->queue.sleepers ? c->queue.sleepers->wake_tsc : 0;
    spin_unlock(&c->queue.lock);
}

/* Sleep at least `ns` nanoseconds. The thread goes in its CPU's list of
   sleepers, and that CPU's timer is armed for the first of them, so it
   wakes when its time comes, not at the next 10 ms tick after. */
void thread_sleep_ns(uint64_t ns) {
    if (tsc_per_ms == 0) {                      /* too early in boot: no TSC rate yet */
        timer_sleep((ns + 999999) / 1000000);
        return;
    }
    uint64_t flags;
    lock_my_queue(&flags);
    struct cpu *c = cpu_current();
    struct thread *t = c->current;
    /* Killed on the way here (kill_locked could not end it then): only a
       short sleep, so that it gets to its end soon. */
    if (t->kill_pending && ns > 1000000) ns = 1000000;
    t->wake_tsc = tsc_now() + ns_to_tsc(ns);
    t->state = THREAD_SLEEPING;
    sleepers_add(&c->queue, t);
    lapic_timer_arm();                          /* perhaps sooner than it was */
    schedule();
    unlock_my_queue(flags);
}

void thread_sleep(uint64_t ms) {
    thread_sleep_ns(ms * 1000000);
}

bool thread_block_timeout(uint64_t ns) {
    if (tsc_per_ms == 0) return false;
    uint64_t flags;
    lock_my_queue(&flags);
    struct cpu *c = cpu_current();
    struct thread *t = c->current;
    t->timed_out = false;
    if (t->wakeup_pending) {
        t->wakeup_pending = false;              /* the wake-up already came */
    } else {
        t->wake_tsc = tsc_now() + ns_to_tsc(ns);
        t->state = THREAD_BLOCKED;
        sleepers_add(&c->queue, t);
        lapic_timer_arm();
        schedule();
    }
    unlock_my_queue(flags);
    return !t->timed_out;
}

void thread_block(void) {
    uint64_t flags;
    lock_my_queue(&flags);
    struct thread *t = cpu_current()->current;
    if (t->wakeup_pending) {
        t->wakeup_pending = false;      /* the wake-up already came: don't wait */
    } else {
        t->state = THREAD_BLOCKED;
        schedule();
    }
    unlock_my_queue(flags);
}

bool thread_interrupted(void) {
    struct thread *t = thread_current();
    return t->kill_pending || thread_signal_pending(t);
}

bool thread_block_interruptible(void) {
    struct thread *t = thread_current();
    t->interruptible = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);     /* pairs with thread_kill's check */
    if (!thread_interrupted()) thread_block();
    t->interruptible = false;
    return !thread_interrupted();
}

void wait_queue_add(struct wait_queue *q, struct thread *t) {
    t->wait_queue_next = q->first;
    q->first = t;
}

void wait_queue_remove(struct wait_queue *q, struct thread *t) {
    for (struct thread **link = &q->first; *link; link = &(*link)->wait_queue_next) {
        if (*link == t) {
            *link = t->wait_queue_next;
            return;
        }
    }
}

bool wait_queue_sleep(struct wait_queue *q, struct lock *lock) {
    struct thread *me = thread_current();
    wait_queue_add(q, me);
    lock_release(lock);
    bool ok = thread_block_interruptible();
    lock_acquire(lock);
    wait_queue_remove(q, me);
    return ok;
}

void wait_queue_wake_all(struct wait_queue *q) {
    /* They stay in the queue: each takes itself out when it runs. */
    for (struct thread *t = q->first; t; t = t->wait_queue_next) thread_unblock(t);
}

void thread_unblock(struct thread *t) {
    struct run_queue *q = lock_home(t);
    if (t->state == THREAD_BLOCKED) {
        make_ready(t);
    } else if (t->state != THREAD_DEAD) {
        /* It has not blocked yet: leave it a note (step 34). */
        t->wakeup_pending = true;
    }
    lock_release(&q->lock);
}
