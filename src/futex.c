#include "futex.h"
#include "lock.h"
#include "memory.h"
#include "mmap.h"
#include "syscall.h"
#include "thread.h"
#include "vmm.h"
#include "inos/errno.h"

#define BUCKETS 64

/* A sleeping thread, on its own kernel stack while it waits. */
struct waiter {
    uint64_t space, address;            /* which word: the key */
    struct thread *thread;
    bool woken;
    struct waiter *next;
};

static struct lock futex_lock;          /* guards every bucket */
LOCK_STATS(futex, &futex_lock, "futex");
static struct waiter *buckets[BUCKETS];

static struct waiter **bucket_of(uint64_t space, uint64_t address) {
    uint64_t h = (address >> 2) ^ (space >> 12);
    h ^= h >> 17;
    return &buckets[(h * 0x9E3779B97F4A7C15ull) >> 58];      /* 64 = 2^6 buckets */
}

static void unlink(struct waiter *w) {
    for (struct waiter **link = bucket_of(w->space, w->address); *link; link = &(*link)->next) {
        if (*link == w) {
            *link = w->next;
            return;
        }
    }
}

int64_t futex_wait(uint64_t address, uint32_t expected, uint64_t ns) {
    if (address & 3) return -EINVAL;
    struct thread *me = thread_current(), *p = thread_process(me);
    /* Hold the memory map, so the word's page stays where it is: map it
       now (it may fault), then read it again through its frame under the
       futex lock, which faults never take. */
    bool locked = vm_enter(p);
    uint32_t value;
    if (!copy_from_user(&value, address, sizeof(value))) {
        vm_leave(p, locked);
        return -EFAULT;
    }
    uint64_t frame = vmm_translate_user(p->address_space, address & ~0xFFFull);
    if (frame == 0) {
        vm_leave(p, locked);
        return -EFAULT;
    }
    volatile uint32_t *word = (volatile uint32_t *)((uint8_t *)phys_to_virt(frame & ~0xFFFull) +
                                                    (address & 0xFFF));
    struct waiter w = { p->address_space, address, me, false, NULL };
    lock_acquire(&futex_lock);
    if (*word != expected) {
        lock_release(&futex_lock);
        vm_leave(p, locked);
        return -EAGAIN;
    }
    struct waiter **b = bucket_of(w.space, w.address);
    w.next = *b;
    *b = &w;
    me->interruptible = true;           /* a signal or a kill ends the wait */
    lock_release(&futex_lock);
    vm_leave(p, locked);

    __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* pairs with thread_kill's check */
    bool timed_out = false;
    if (!thread_interrupted()) {
        if (ns) timed_out = !thread_block_timeout(ns);
        else thread_block();
    }
    me->interruptible = false;
    lock_acquire(&futex_lock);
    bool woken = w.woken;
    if (!woken) unlink(&w);
    lock_release(&futex_lock);
    if (woken) return 0;
    if (thread_interrupted()) return -EINTR;
    return timed_out ? -ETIMEDOUT : 0;
}

int64_t futex_wake(uint64_t address, uint64_t count) {
    if (address & 3) return -EINVAL;
    uint64_t space = process_current()->address_space;
    int64_t woken = 0;
    lock_acquire(&futex_lock);
    struct waiter **link = bucket_of(space, address);
    while (*link && (uint64_t)woken < count) {
        struct waiter *w = *link;
        if (w->space == space && w->address == address) {
            *link = w->next;
            w->woken = true;
            thread_unblock(w->thread);
            woken++;
        } else {
            link = &w->next;
        }
    }
    lock_release(&futex_lock);
    return woken;
}
