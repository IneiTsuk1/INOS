#pragma once
#include <stdint.h>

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

/* A spinlock: only one thread at a time, on any CPU, can hold it. While it
   is held, interrupts are off on the holder's CPU, so the timer cannot
   switch that CPU to another thread (which might then wait for the lock
   forever), and an interrupt handler on that CPU cannot try to take it. */
struct lock {
    volatile int locked;
    uint64_t flags;             /* the interrupt flag from before acquiring */
};

/* In smpcall.c (step 38). */
void smp_call_poll(void);

/* Just the waiting part, for code that switches interrupts off itself. */
static inline void spin_lock(struct lock *lock) {
    /* Atomically set locked = 1 and get the old value. If it was already 1,
       a thread on another CPU holds the lock: wait for it. */
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE)) {
        __asm__ volatile ("pause");   /* tell the CPU we are spinning */
        /* Interrupts are off while we spin, so an IPI cannot reach us.
           If the lock's holder is waiting for us to answer one (a TLB
           shootdown, step 38), we must answer here, or both CPUs wait
           for each other forever. */
        smp_call_poll();
    }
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
