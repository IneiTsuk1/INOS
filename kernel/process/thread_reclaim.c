#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "lock.h"
#include "trace.h"

/* ---- Swap: taking pages from other programs ------------------------------

   A thread that needs memory may write other programs' pages to swap.
   It may change their page tables only while they cannot: not inside a
   system call or page fault (where they map and unmap), and not freed.
   Like Dekker's algorithm: the taker sets reclaim_busy and then looks at
   in_syscall and in_fault; the owner counts itself in and then looks at
   reclaim_busy, and waits while it is set. With a full fence on both
   sides, at least one of them sees the other, so they never both go on.
   A program running in user mode meanwhile is fine: a page it touches
   after its entry was taken faults, and the fault waits.

   In a program with several threads, one of them is nearly always inside a
   system call (waiting for a lock, say), so that would never find a moment.
   But there, whoever uses the page tables holds the process's vm_mutex
   (vm_enter): so the taker takes that, if it is free. Never by waiting: it
   may hold its own program's, and two such could wait for each other.
   Its last other thread may end meanwhile; the first one then needs no
   mutex any more, which is why vm_enter looks at reclaim_busy too. */

/* With reclaim_busy set: is nothing else using t's page tables, and will
   nothing until thread_reclaim_end? */
static bool reclaim_keeps_out(struct thread *t) {
    if (t->state == THREAD_DEAD) return false;
    if (__atomic_load_n(&t->extra_threads, __ATOMIC_SEQ_CST) > 0 || trace_shares_memory(t)) {
        return mutex_trylock(&t->vm_mutex);
    }
    return __atomic_load_n(&t->in_syscall, __ATOMIC_SEQ_CST) == 0 &&
           __atomic_load_n(&t->in_fault, __ATOMIC_SEQ_CST) == 0;
}

struct thread *thread_reclaim_next(int after) {
    struct thread *me = process_current(), *found = NULL;
    lock_acquire(&threads_lock);
    struct thread *start = find_locked(after);
    struct thread *begin = start ? start->next : threads_first, *t = begin;
    do {
        if (t != me && t->id >= 0 && t->address_space && !t->no_swap && t->resident_pages > 0 &&
            t->owner == NULL && t->state != THREAD_NEW && t->state != THREAD_DEAD) {
            int idle = 0;
            if (__atomic_compare_exchange_n(&t->reclaim_busy, &idle, 1, false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                if (reclaim_keeps_out(t)) {
                    found = t;
                    thread_current()->mutexes_held++;   /* as with a mutex: a kill waits for the end */
                    break;
                }
                __atomic_store_n(&t->reclaim_busy, 0, __ATOMIC_SEQ_CST);
            }
        }
        t = t->next;
    } while (t != begin);                       /* round the ring once */
    lock_release(&threads_lock);
    return found;
}

struct thread *thread_take_memory(int id, bool *gone) {
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    *gone = t == NULL || t->state == THREAD_DEAD || t->address_space == 0 || t->owner != NULL;
    int idle = 0;
    if (*gone || !__atomic_compare_exchange_n(&t->reclaim_busy, &idle, 1, false,
                                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        t = NULL;
    } else if (mutex_trylock(&t->vm_mutex)) {
        thread_current()->mutexes_held++;       /* as thread_reclaim_next */
    } else {
        __atomic_store_n(&t->reclaim_busy, 0, __ATOMIC_SEQ_CST);
        t = NULL;
    }
    lock_release(&threads_lock);
    return t;
}

void thread_reclaim_end(struct thread *t) {
    mutex_count_down(thread_current());
    if (__atomic_load_n(&t->vm_mutex.owner, __ATOMIC_ACQUIRE) == thread_current()) mutex_unlock(&t->vm_mutex);
    __atomic_store_n(&t->reclaim_busy, 0, __ATOMIC_SEQ_CST);
}

void thread_reclaim_wait(struct thread *t) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (__atomic_load_n(&t->reclaim_busy, __ATOMIC_SEQ_CST)) thread_sleep(1);
}
