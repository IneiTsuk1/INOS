#include "mutex.h"
#include "thread.h"
#include "print.h"
#include "string.h"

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
        uint64_t start = tsc_now();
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
        m->wait_tsc += tsc_now() - start;
    }
    me->mutexes_held++;
    lock_release(&m->guard);
}

bool mutex_trylock(struct mutex *m) {
    struct thread *me = thread_current();
    lock_acquire(&m->guard);
    bool ok = !m->held;
    if (ok) {
        m->taken++;
        m->held = true;
        m->owner = me;
        me->mutexes_held++;
    }
    lock_release(&m->guard);
    return ok;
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

/* ---- Reader-writer mutex -------------------------------------------------- */

/* Wake the waiters that can go now: the first one if it wants it alone
   and nobody holds it, or every reader at the front of the line. Called
   with the guard held. */
static void rw_wake(struct rwmutex *m) {
    while (m->first_waiter && !m->writer) {
        struct thread *t = m->first_waiter;
        if (t->rw_wants_write) {
            if (m->readers > 0) return;
            m->writer = true;
        } else {
            m->readers++;
        }
        m->first_waiter = t->wait_next;
        if (m->first_waiter == NULL) m->last_waiter = NULL;
        t->rw_granted = true;
        thread_unblock(t);
        if (t->rw_wants_write) return;
    }
}

static void rw_lock(struct rwmutex *m, bool write) {
    struct thread *me = thread_current();
    lock_acquire(&m->guard);
    m->stats.taken++;
    bool free_now = write ? (!m->writer && m->readers == 0) : !m->writer;
    if (free_now && m->first_waiter == NULL) {
        if (write) m->writer = true;
        else m->readers++;
    } else {
        m->stats.waited++;
        uint64_t start = tsc_now();
        me->wait_next = NULL;
        me->rw_wants_write = write;
        me->rw_granted = false;
        if (m->last_waiter) m->last_waiter->wait_next = me;
        else m->first_waiter = me;
        m->last_waiter = me;
        me->waiting_for_mutex = true;
        while (!me->rw_granted) {
            lock_release(&m->guard);
            thread_block();
            lock_acquire(&m->guard);
        }
        me->waiting_for_mutex = false;
        m->stats.wait_tsc += tsc_now() - start;
    }
    me->mutexes_held++;
    lock_release(&m->guard);
}

void rwmutex_read_lock(struct rwmutex *m)  { rw_lock(m, false); }
void rwmutex_write_lock(struct rwmutex *m) { rw_lock(m, true); }

void rwmutex_read_unlock(struct rwmutex *m) {
    struct thread *me = thread_current();
    lock_acquire(&m->guard);
    me->mutexes_held--;
    m->readers--;
    rw_wake(m);
    lock_release(&m->guard);
}

void rwmutex_write_unlock(struct rwmutex *m) {
    struct thread *me = thread_current();
    lock_acquire(&m->guard);
    me->mutexes_held--;
    m->writer = false;
    rw_wake(m);
    lock_release(&m->guard);
}

/* ---- Lock statistics ----------------------------------------------------- */

extern const struct lock_name __start_lock_names[], __stop_lock_names[];

void locks_list(void) {
    kprintf("  spinlocks          taken   contended     cycles waited (avg)\n");
    for (const struct lock_name *n = __start_lock_names; n < __stop_lock_names; n++) {
        if (!n->lock) continue;
        struct lock *l = n->lock;
        uint64_t avg = l->contended ? l->wait_tsc / l->contended : 0;
        kprintf("  %s", n->name);
        for (int pad = 16 - (int)strlen(n->name); pad > 0; pad--) kprintf(" ");
        kprintf(" %9lu  %9lu (%2lu%%)  %12lu (%lu)\n", l->acquired, l->contended,
                l->acquired ? l->contended * 100 / l->acquired : 0, l->wait_tsc, avg);
    }
    kprintf("  mutexes            taken      waited  microseconds slept\n");
    for (const struct lock_name *n = __start_lock_names; n < __stop_lock_names; n++) {
        if (!n->mutex) continue;
        struct mutex *m = n->mutex;
        kprintf("  %s", n->name);
        for (int pad = 16 - (int)strlen(n->name); pad > 0; pad--) kprintf(" ");
        kprintf(" %9lu  %9lu (%2lu%%)  %12lu\n", m->taken, m->waited,
                m->taken ? m->waited * 100 / m->taken : 0, tsc_to_us(m->wait_tsc));
    }
}

void locks_reset(void) {
    for (const struct lock_name *n = __start_lock_names; n < __stop_lock_names; n++) {
        if (n->lock) n->lock->acquired = n->lock->contended = n->lock->wait_tsc = 0;
        if (n->mutex) n->mutex->taken = n->mutex->waited = n->mutex->wait_tsc = 0;
    }
}
