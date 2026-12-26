#include "mutex.h"
#include "thread.h"
#include "print.h"
#include "string.h"

/* ---- Priority inheritance ------------------------------------------------

   A thread that waits lends its rank (thread_rank) to whoever holds what it
   waits for. That one may be waiting too: then the loan goes on to the
   holder of that, and so on. To follow the chain, waits_for and the
   holders of every mutex WITH WAITERS must stand still, so they change only
   with lending_lock held. A mutex that nobody waits for never takes it.

   Order: a mutex's guard, then lending_lock, then a run queue's lock.

   A loan ends when its holder has no mutex left, not when it lets go of the
   one that was asked for: a little too late for one that holds several, but
   then nobody has to keep a list of what each thread holds. */

static struct lock lending_lock;
LOCK_STATS(lending, &lending_lock, "lending");
static bool inheritance = true;

#define CHAIN_MAX 8             /* mutexes in a row: longer is a deadlock */

void mutex_inheritance_set(bool on) {
    inheritance = on;
}

bool mutex_inheritance(void) {
    return inheritance;
}

/* With lending_lock held: lend `rank` to t, and along the chain. */
static void lend(struct thread *t, int64_t rank, int depth) {
    if (depth == CHAIN_MAX || !thread_lend_rank(t, rank)) return;   /* it is as urgent already */
    if (t->waits_for && t->waits_for->owner) {
        lend(t->waits_for->owner, rank, depth + 1);
    } else if (t->waits_for_rw) {
        for (int i = 0; i < RW_HOLDERS; i++) {
            if (t->waits_for_rw->holders[i]) lend(t->waits_for_rw->holders[i], rank, depth + 1);
        }
    }
}

/* The most urgent of a line of waiters. */
static int64_t line_rank(const struct thread *waiter) {
    int64_t best = RANK_NONE;
    for (; waiter; waiter = waiter->wait_next) {
        int64_t rank = thread_rank(waiter);
        if (rank < best) best = rank;
    }
    return best;
}

void mutex_count_down(struct thread *me) {
    /* Nobody can lend us anything now: that takes the guard of a mutex we hold. */
    if (--me->mutexes_held == 0 && me->lent_rank != RANK_NONE) thread_return_rank();
}

/* ---- Mutex --------------------------------------------------------------- */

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
        lock_acquire(&lending_lock);
        me->waits_for = m;
        if (inheritance) lend(m->owner, thread_rank(me), 0);
        lock_release(&lending_lock);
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
    mutex_count_down(me);
    struct thread *next = m->first_waiter;
    if (next) {
        /* Hand it straight to the thread that has waited longest: it stays
           held, so we cannot take it back before that thread wakes up. */
        m->first_waiter = next->wait_next;
        if (m->first_waiter == NULL) m->last_waiter = NULL;
        lock_acquire(&lending_lock);
        m->owner = next;
        next->waits_for = NULL;
        if (inheritance) lend(next, line_rank(m->first_waiter), 0);     /* those behind it wait for it now */
        lock_release(&lending_lock);
        thread_unblock(next);
    } else {
        m->held = false;
        m->owner = NULL;
    }
    lock_release(&m->guard);
}

/* ---- Reader-writer mutex -------------------------------------------------- */

static void add_holder(struct rwmutex *m, struct thread *t) {
    for (int i = 0; i < RW_HOLDERS; i++) {
        if (m->holders[i] == NULL) {
            m->holders[i] = t;
            return;
        }
    }
}

/* With the guard and lending_lock held. */
static void lend_to_holders(struct rwmutex *m, int64_t rank) {
    for (int i = 0; inheritance && i < RW_HOLDERS; i++) {
        if (m->holders[i]) lend(m->holders[i], rank, 0);
    }
}

static void remove_holder(struct rwmutex *m, struct thread *t) {
    for (int i = 0; i < RW_HOLDERS; i++) {
        if (m->holders[i] == t) {
            m->holders[i] = NULL;
            return;
        }
    }
}

/* Wake the waiters that can go now: the first one if it wants it alone
   and nobody holds it, or every reader at the front of the line. Those still
   in the line wait for them from here on, and lend them their rank. Called
   with the guard and lending_lock held. */
static void rw_wake(struct rwmutex *m) {
    while (m->first_waiter && !m->writer) {
        struct thread *t = m->first_waiter;
        if (t->rw_wants_write) {
            if (m->readers > 0) break;
            m->writer = true;
        } else {
            m->readers++;
        }
        m->first_waiter = t->wait_next;
        if (m->first_waiter == NULL) m->last_waiter = NULL;
        add_holder(m, t);
        t->waits_for_rw = NULL;
        t->rw_granted = true;
        thread_unblock(t);                      /* it cannot go on before it gets the guard */
    }
    lend_to_holders(m, line_rank(m->first_waiter));
}

/* Let go of m, which me holds, and let others go on. */
static void rw_unlock(struct rwmutex *m, bool write) {
    struct thread *me = thread_current();
    lock_acquire(&m->guard);
    bool waited_for = m->first_waiter != NULL;
    if (waited_for) lock_acquire(&lending_lock);
    remove_holder(m, me);
    if (write) m->writer = false;
    else m->readers--;
    if (waited_for) lock_release(&lending_lock);
    mutex_count_down(me);
    if (waited_for) {
        lock_acquire(&lending_lock);
        rw_wake(m);
        lock_release(&lending_lock);
    }
    lock_release(&m->guard);
}

static void rw_lock(struct rwmutex *m, bool write) {
    struct thread *me = thread_current();
    lock_acquire(&m->guard);
    m->stats.taken++;
    bool free_now = write ? (!m->writer && m->readers == 0) : !m->writer;
    if (free_now && m->first_waiter == NULL) {
        if (write) m->writer = true;
        else m->readers++;
        add_holder(m, me);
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
        lock_acquire(&lending_lock);
        me->waits_for_rw = m;
        lend_to_holders(m, thread_rank(me));
        lock_release(&lending_lock);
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

void rwmutex_read_unlock(struct rwmutex *m)  { rw_unlock(m, false); }
void rwmutex_write_unlock(struct rwmutex *m) { rw_unlock(m, true); }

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
