#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cpu.h"
#include "kstack.h"
#include "lock.h"
#include "thread.h"

/* What the files about threads share: thread.c, scheduler.c, sleep.c, idle.c,
   sched_attr.c, thread_signal.c, thread_halt.c, thread_reclaim.c and
   thread_info.c. Nothing else should include it; thread.h is for the rest.

   Two kinds of lock (step 35):

   - Each CPU's run queue lock (cpus[n].queue.lock) guards that CPU's
     list of ready threads, AND the state of every thread whose `cpu` is
     n: running there, waiting in its queue, asleep or blocked after
     running there. A thread's `cpu` only changes while both the old and
     the new CPU's locks are held.
   - threads_lock guards the list of all threads (for ps, kill, the
     reaper and waking sleepers) and
     threads_next_id. It never guards a state.

   Order: threads_lock first, then queue locks, and two queue locks in
   the order of their CPU numbers. Taking them in one order everywhere
   means two CPUs can never each hold one and wait for the other. */
extern struct lock threads_lock;
extern struct thread *threads_first;    /* main: the list starts here, and it never ends */
extern int threads_next_id;             /* the id that the next thread gets */

#define STACK_SIZE KSTACK_SIZE        /* 16 KiB, with a guard page below (step 40) */
#define TIME_SLICE 5            /* ticks: 50 ms at 100 Hz */

/* ---- thread.c */

/* The thread with this id, dead or alive, or NULL. With threads_lock held. */
struct thread *find_locked(int id);
void mark_dead(struct thread *t);                       /* with its queue locked */
void add_times(struct thread *t, uint64_t run);         /* its program has ended */

/* ---- scheduler.c. Except for lock_home and lock_pair, call these with the
   queue locked that the thread belongs to. */

/* Lock the queue that owns thread t's state. */
struct run_queue *lock_home(struct thread *t);
/* Lock the queues of two CPUs (or of one, if they are the same). */
void lock_pair(int a, int b);
void unlock_pair(int a, int b);

void queue_add(struct run_queue *q, struct thread *t);
bool queue_remove(struct run_queue *q, struct thread *t);       /* false: it was not in it */
void make_ready(struct thread *t);
void rank_changed(struct thread *t);
void poke_cpu(int n, const struct thread *t);           /* t was just added to CPU n's queue */
void wake_a_thief(int n, const struct thread *t);       /* t waits there: an idle CPU may take it */
int least_busy_cpu(uint64_t allowed);                   /* needs no lock */

/* Switch to the next thread of this CPU, with its queue locked and interrupts
   off; back in the old thread, with the queue locked of the CPU it is on then. */
void schedule(void);
void finish_move(void);                                 /* the first thing after a switch */

/* For the idle thread, with no queue locked. */
bool steal_a_thread(void);
bool work_elsewhere(void);

/* The CPUs t may run on: its affinity, or the one that keeps its reservation. */
static inline uint64_t usable_cpus(const struct thread *t) {
    return t->policy == SCHED_DEADLINE ? (uint64_t)1 << t->reserve.cpu : t->affinity;
}

static inline bool allowed_on(const struct thread *t, int cpu) {
    return (usable_cpus(t) >> cpu) & 1;
}

/* Take this CPU's queue lock, with interrupts off (saved in *flags). */
static inline void lock_my_queue(uint64_t *flags) {
    *flags = interrupts_off();
    spin_lock(&cpu_current()->queue.lock);
}

/* Let go of the queue lock we got back after schedule(): the lock of the
   CPU we are on NOW, which may not be the one we locked before. */
static inline void unlock_my_queue(uint64_t flags) {
    spin_unlock(&cpu_current()->queue.lock);
    interrupts_restore(flags);
}

/* ---- sleep.c, idle.c, sched_attr.c, thread_info.c */

void sleepers_remove(struct run_queue *q, struct thread *t);    /* with q's lock held */
void idle_main(void *arg);
void drop_reservation(struct thread *t);                /* with its queue locked */
uint64_t running_for(const struct thread *t);           /* since it last got its CPU */
