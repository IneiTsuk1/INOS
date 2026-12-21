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

void mutex_lock(struct mutex *m);
void mutex_unlock(struct mutex *m);
