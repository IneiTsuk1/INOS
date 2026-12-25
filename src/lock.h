#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "tsc.h"

#ifdef INOS_UNIT_TEST
/* The unit tests run as an ordinary program (make unit), which may not
   touch the interrupt flag, and has no interrupts to keep out. */
static inline uint64_t interrupts_off(void) { return 0; }
static inline void interrupts_restore(uint64_t flags) { (void)flags; }
#else
/* Switch interrupts off, and return the old flags so they can be restored. */
static inline uint64_t interrupts_off(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

/* Switch interrupts back on, if they were on when interrupts_off was called. */
static inline void interrupts_restore(uint64_t flags) {
    if (flags & 0x200) __asm__ volatile ("sti" : : : "memory");   /* bit 9: IF */
}
#endif

/* A spinlock: only one thread at a time, on any CPU, can hold it. While it
   is held, interrupts are off on the holder's CPU, so the timer cannot
   switch that CPU to another thread (which might then wait for the lock
   forever), and an interrupt handler on that CPU cannot try to take it. */
struct lock {
    volatile int locked;
    uint64_t flags;             /* the interrupt flag from before acquiring */
    /* Statistics, for the locks command. Written only by the holder. */
    uint64_t acquired;          /* times it was taken                   */
    uint64_t contended;         /* of those, times someone else had it  */
    uint64_t wait_tsc;          /* TSC time spent spinning for it       */
};

/* Name a lock (or a mutex) for the locks command: put this next to its
   definition. The names go in a section of their own, which locks_list
   walks; nothing runs at boot. */
struct lock_name {
    const char *name;
    struct lock *lock;          /* one of these two */
    struct mutex *mutex;
};
#define LOCK_STATS(id, pointer, text) \
    static const struct lock_name lock_name_##id __attribute__((section("lock_names"), used)) = \
        { text, pointer, 0 }
#define MUTEX_STATS(id, pointer, text) \
    static const struct lock_name lock_name_##id __attribute__((section("lock_names"), used)) = \
        { text, 0, pointer }

/* Print every named lock's statistics (mutex.c), or set them to 0. */
void locks_list(void);
void locks_reset(void);

/* In smpcall.c (step 38). */
void smp_call_poll(void);

/* Just the waiting part, for code that switches interrupts off itself. */
static inline void spin_lock(struct lock *lock) {
    /* Atomically set locked = 1 and get the old value. If it was already 1,
       a thread on another CPU holds the lock: wait for it (and time the
       wait: only then, so a free lock costs nothing more). */
    if (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE)) {
        uint64_t start = tsc_now();
        while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE)) {
            __asm__ volatile ("pause");   /* tell the CPU we are spinning */
            /* Interrupts are off while we spin, so an IPI cannot reach us.
               If the lock's holder is waiting for us to answer one (a TLB
               shootdown, step 38), we must answer here, or both CPUs wait
               for each other forever. */
            smp_call_poll();
        }
        lock->contended++;
        lock->wait_tsc += tsc_now() - start;
    }
    lock->acquired++;
}

/* Take the lock only if it is free right now. */
static inline bool spin_trylock(struct lock *lock) {
    if (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE)) return false;
    lock->acquired++;
    return true;
}

static inline void spin_unlock(struct lock *lock) {
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

static inline void lock_acquire(struct lock *lock) {
    uint64_t flags = interrupts_off();
    spin_lock(lock);
    lock->flags = flags;        /* only the holder writes this */
}

static inline void lock_release(struct lock *lock) {
    uint64_t flags = lock->flags;   /* read it before another CPU can take the lock */
    spin_unlock(lock);
    interrupts_restore(flags);
}
