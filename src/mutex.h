#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "lock.h"

struct thread;

/* A sleeping lock (step 36). Like a spinlock, only one thread at a time
   can hold it. Unlike a spinlock, a thread that has to wait goes to sleep
   (blocks), so its CPU runs something else, and interrupts stay on while
   the mutex is held. Use it for things held a long time, such as a disk
   read. Never use it in an interrupt handler: those cannot sleep. */
struct mutex {
    struct lock guard;          /* a spinlock that guards the fields below, briefly */
    bool held;
    struct thread *owner;
    struct thread *first_waiter, *last_waiter;   /* sleeping until it is free */
    uint64_t taken;             /* statistics, for the locks command */
    uint64_t waited;            /* times a thread had to sleep for it */
    uint64_t wait_tsc;          /* TSC time threads slept waiting for it */
};

/* Priority inheritance: while a thread waits for a mutex, the one that
   holds it is at least as urgent as the waiter, and so is the one that that
   one waits for, and so on. It ends when the holder has let go of every
   mutex it holds. On unless switched off, to measure what it does. */
void mutex_inheritance_set(bool on);
bool mutex_inheritance(void);

/* The running thread `me` lets go of a mutex, or of something that counts as
   one (mutexes_held). */
void mutex_count_down(struct thread *me);

void mutex_lock(struct mutex *m);
/* Take it only if it is free now: false if not. Never sleeps. */
bool mutex_trylock(struct mutex *m);
void mutex_unlock(struct mutex *m);

/* A sleeping reader-writer lock: many threads may hold it shared (to
   read), or one alone (to change things). Waiters are served in the order
   they came, so a stream of readers cannot keep a writer out forever.
   Statistics go in `stats` (shown by the locks command if named). */
#define RW_HOLDERS 4
struct rwmutex {
    struct lock guard;
    int readers;                /* holding it shared now */
    bool writer;                /* held alone now        */
    struct thread *holders[RW_HOLDERS]; /* who does, for priority inheritance: readers past
                                   these are not in here, and are lent nothing */
    struct thread *first_waiter, *last_waiter;
    struct mutex stats;         /* only its counters are used */
};

void rwmutex_read_lock(struct rwmutex *m);
void rwmutex_read_unlock(struct rwmutex *m);
void rwmutex_write_lock(struct rwmutex *m);
void rwmutex_write_unlock(struct rwmutex *m);
