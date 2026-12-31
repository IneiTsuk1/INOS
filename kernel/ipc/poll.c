#include "poll.h"
#include "lock.h"
#include "thread.h"

static struct lock poll_lock;           /* guards both below */
LOCK_STATS(poll, &poll_lock, "poll");
static uint64_t generation;
static struct wait_queue waiting;

void poll_notify(void) {
    /* Cheap when nobody polls: no lock. The count goes up first, then we
       look for pollers; a poller adds itself first, then looks at the
       count (poll_wait). With a fence on each side, one sees the other. */
    __atomic_add_fetch(&generation, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&waiting.first, __ATOMIC_SEQ_CST) == NULL) return;
    lock_acquire(&poll_lock);
    wait_queue_wake_all(&waiting);
    lock_release(&poll_lock);
}

uint64_t poll_generation(void) {
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

bool poll_wait(uint64_t seen, uint64_t ns) {
    struct thread *me = thread_current();
    lock_acquire(&poll_lock);
    wait_queue_add(&waiting, me);
    me->interruptible = true;
    lock_release(&poll_lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* pairs with poll_notify and thread_kill */
    if (__atomic_load_n(&generation, __ATOMIC_SEQ_CST) == seen && !thread_interrupted()) {
        thread_block_timeout(ns);
    }
    me->interruptible = false;
    lock_acquire(&poll_lock);
    wait_queue_remove(&waiting, me);
    lock_release(&poll_lock);
    return !thread_interrupted();
}
