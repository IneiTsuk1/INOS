#include "mutex.h"
#include "thread.h"

void mutex_lock(struct mutex *m) {
    struct thread *me = thread_current();
    lock_acquire(&m->guard);
    m->taken++;
    if (!m->held) {
        m->held = true;                 /* free: it is ours at once */
        m->owner = me;
    } else {
        /* Join the back of the line of waiters, and sleep until
           mutex_unlock hands the mutex to us. The guard must be let go
           while we sleep: mutex_unlock needs it. If the wake-up comes
           before we block, thread_block returns at once (step 34), and
           the loop checks again. */
        m->waited++;
        me->wait_next = NULL;
        if (m->last_waiter) m->last_waiter->wait_next = me;
        else m->first_waiter = me;
        m->last_waiter = me;
        me->waiting_for_mutex = true;
        while (m->owner != me) {
            lock_release(&m->guard);
            thread_block();
            lock_acquire(&m->guard);
        }
        me->waiting_for_mutex = false;
    }
    me->mutexes_held++;
    lock_release(&m->guard);
}

void mutex_unlock(struct mutex *m) {
    struct thread *me = thread_current();
    lock_acquire(&m->guard);
    me->mutexes_held--;
    struct thread *next = m->first_waiter;
    if (next) {
        /* Hand it straight to the thread that has waited longest: it stays
           held, so we cannot take it back before that thread wakes up. */
        m->first_waiter = next->wait_next;
        if (m->first_waiter == NULL) m->last_waiter = NULL;
        m->owner = next;
        thread_unblock(next);
    } else {
        m->held = false;
        m->owner = NULL;
    }
    lock_release(&m->guard);
}
