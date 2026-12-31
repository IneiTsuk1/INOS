#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The arithmetic of CPU time that is promised to a thread (a reservation)
   and of time that a program may not exceed (a limit). No locks and no
   clocks in here: scheduler.c calls these with its own. Times are TSC ticks. */

/* "At least `runtime` in every `period`", for one thread. While budget is
   left, the thread goes before all that have no reservation; among
   those that have one, the one whose period ends first (its deadline) goes
   first. When the budget is used up it is an ordinary thread until the
   period is over: it is not stopped, and it cannot starve the others. */
struct reservation {
    uint64_t runtime, period;
    uint64_t deadline;          /* when this period ends */
    int64_t budget;             /* what is left of runtime in it */
    uint32_t share;             /* runtime / period, in millionths of a CPU */
    int cpu;                    /* the CPU that keeps this share free for it */
    uint64_t missed;            /* periods that ended before it got its runtime */
    uint64_t overran;           /* periods in which it wanted more */
};

#define RESERVE_WHOLE 1000000u  /* a share of 1: a whole CPU */
#define RESERVE_MOST   800000u  /* of each CPU: the rest stays for the others */

/* What share of a CPU that is, rounded up. In nanoseconds, up to an hour. */
uint32_t reserve_share(uint64_t runtime, uint64_t period);

/* Its thread has become ready after a sleep: does its period go on, or
   does a new one begin now? */
void reserve_wake(struct reservation *r, uint64_t now);

/* Its thread is ready or running: if the period is over, begin the next. */
void reserve_refresh(struct reservation *r, uint64_t now);

/* Its thread ran for `used`. */
void reserve_charge(struct reservation *r, uint64_t used);

/* "At most `percent` of a CPU", for all the threads of a program: what they
   used is paid back at that rate, and while they are more than a window's
   worth behind they wait. */
struct cpu_limit {
    uint32_t percent;           /* of one CPU, so 200 is two; 0: no limit */
    uint64_t start;             /* of the window that goes on now */
    uint64_t used;              /* and not paid back yet: changed with atomics */
};

/* How long must the program wait before it may run again? 0: it may now. */
uint64_t limit_wait(struct cpu_limit *l, uint64_t now, uint64_t window);
