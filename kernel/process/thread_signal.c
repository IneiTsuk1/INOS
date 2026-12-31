#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "caps.h"
#include "lock.h"
#include "cpu.h"
#include "trace.h"
#include "process.h"
#include "inos/errno.h"

/* Signals and kills, sent to a thread, a program or a process group. (What a
   program does with one is in signal.c.) */

/* POSIX's rule for kill (item 71): with CAP_PROCESSES, anything; without,
   only a process whose real or effective user id is ours. */
static bool may_act_on_locked(const struct thread *me, struct thread *t) {
    const struct thread *p = thread_process(t);
    bool ours = p == me || p->parent_id == me->id;
    if ((me->denied & DENY_PROCESSES) && !ours) return false;
    if (caps_of(me) & CAP_PROCESSES) return true;
    /* Root without it: being root too is no reason, as every service is. */
    bool root_counts = ours || !(me->caps_dropped & CAP_PROCESSES);
    uint32_t mine[2] = { me->uid, me->euid };
    for (int i = 0; i < 2; i++) {
        if ((mine[i] == p->uid || mine[i] == p->euid) && (mine[i] != 0 || root_counts)) return true;
    }
    return false;
}

bool thread_may_act_on(int id) {
    struct thread *me = process_current();
    if (me == NULL) return true;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    bool ok = t == NULL || t->state == THREAD_DEAD || may_act_on_locked(me, t);
    lock_release(&threads_lock);
    return ok;
}

/* Signal a whole process group, however big. The list of threads is in the
   order of their ids: so a few at a time, each time from where the last ones
   ended. `most` keeps a group that goes on growing from holding us here.
   With `me`, only those that it may signal; *denied: there were others. */
static int signal_group(int group, int sig, const struct thread *me, bool *denied) {
    int ids[64], count, after = 0, sent = 0;
    lock_acquire(&threads_lock);
    int most = threads_next_id;
    lock_release(&threads_lock);
    do {
        count = 0;
        lock_acquire(&threads_lock);
        struct thread *t = threads_first;
        do {
            if (t->group == group && t->address_space != 0 && t->state != THREAD_DEAD && t->id > after &&
                t->id < most && count < 64) {
                if (me == NULL || may_act_on_locked(me, t)) ids[count++] = t->id;
                else *denied = true;
            }
            t = t->next;
        } while (t != threads_first);
        lock_release(&threads_lock);
        for (int i = 0; i < count; i++) sent += sig == 0 ? 1 : thread_signal(ids[i], sig);
        if (count > 0) after = ids[count - 1];
    } while (count == 64);
    return sent;
}

int thread_signal_group_checked(int group, int sig, bool *denied) {
    *denied = false;
    return signal_group(group, sig, process_current(), denied);
}

int thread_signal_group(int group, int sig) {
    bool denied;
    return signal_group(group, sig, NULL, &denied);
}

bool thread_kill(int id) {
    return thread_kill_signal(id, SIGKILL);
}

/* t may be running on another CPU, and looks at kill_pending without a lock:
   the signal is there before it. The first one counts. */
static void mark_killed(struct thread *t, int sig) {
    if (!t->kill_signal) t->kill_signal = sig;
    __atomic_store_n(&t->kill_pending, true, __ATOMIC_RELEASE);
}

/* With threads_lock held: kill t, if it is a user program's thread. A
   status record to report (it ended at once) goes in *ended, for the
   caller to give process_ended once it holds no lock. */
static bool kill_locked(struct thread *t, int sig, struct child_status **ended) {
    /* Only user programs, and not one inside a keyboard read (step 34). */
    if (t->address_space == 0 || t->reading_keyboard) return false;
    bool killed = false;
    struct run_queue *q = lock_home(t);
    /* In the middle of a system call or a page fault, whether its time slice
       ended there or it waits: it may hold memory or a buffer that nobody
       else knows of, or a disk's interrupt may be about to wake it. */
    bool halfway = t->state != THREAD_DEAD && (t->in_syscall > 0 || t->in_fault > 0);
    /* Not started yet: whoever made it is still filling it in, and will let
       it run or give it up. */
    bool unborn = t->state == THREAD_NEW;
    /* A debugger: it lets go of the programs that it watches first (thread_exit). */
    bool debugger = t->traces && t->state != THREAD_DEAD;
    if (t->interruptible || t->state == THREAD_RUNNING || t->mutexes_held > 0 || t->waiting_for_mutex || halfway ||
        unborn || debugger) {
        /* Running on another CPU, holding a mutex (step 36), in a mutex's
           line of waiters, halfway, or new: it cannot just vanish. It ends
           itself at an interrupt or the end of its call, once it holds no
           mutex. */
        mark_killed(t, sig);
        killed = true;
        /* In an interruptible wait (a pipe, a child): wake it, and
           it gives up the wait and ends itself on its way out of
           the kernel. If it has not blocked yet, the note makes
           its thread_block return at once. Only after the mark: one that
           runs may be about to wait. It says so and then looks for the mark,
           so either it sees the mark or we see that it waits. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (t->interruptible) {
            if (t->state == THREAD_BLOCKED) make_ready(t);
            else t->wakeup_pending = true;
        } else if (t->state == THREAD_SLEEPING) {
            make_ready(t);               /* a sleep that may be long: cut it short */
        } else if (t->halted && t->state == THREAD_BLOCKED) {
            make_ready(t);
        }
    } else if (t->state != THREAD_DEAD) {
        if (t->state == THREAD_READY) queue_remove(q, t);
        sleepers_remove(q, t);           /* asleep, or in a timed block */
        mark_dead(t);                    /* the idle thread frees it */
        add_times(t, t->run_tsc);
        /* 130 for SIGINT; the code of exit() if another thread called it. */
        if (t->exit_code) *t->exit_code = t->group_exiting ? t->group_exit_code : 128 + sig;
        *ended = t->status;              /* tell its parent */
        t->status = NULL;
        if (*ended) {
            (*ended)->signal = t->group_exiting ? 0 : sig;
            (*ended)->pgid = t->group;
        }
        killed = true;
    }
    lock_release(&q->lock);
    return killed;
}

/* With threads_lock held: end p's other threads. */
static void kill_members_locked(struct thread *p) {
    p->threads_ending = true;            /* thread_create_member makes no more */
    if (__atomic_load_n(&p->extra_threads, __ATOMIC_SEQ_CST) == 0) return;
    struct thread *t = threads_first;
    do {
        struct child_status *none = NULL;    /* only a process has a record */
        if (t->owner == p) kill_locked(t, SIGKILL, &none);
        t = t->next;
    } while (t != threads_first);
}

void thread_kill_members(struct thread *p) {
    lock_acquire(&threads_lock);
    kill_members_locked(p);
    lock_release(&threads_lock);
}

bool thread_kill_signal(int id, int sig) {
    struct child_status *ended = NULL;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->owner) t = t->owner;     /* one of a program's threads: the program */
    bool killed = t != NULL && kill_locked(t, sig, &ended);
    if (killed) kill_members_locked(t);
    lock_release(&threads_lock);
    process_ended(ended);       /* without our locks: it wakes the parent */
    return killed;
}

/* What a signal does when the program has no handler for it. */
enum default_action { ACT_END, ACT_IGNORE, ACT_STOP, ACT_CONTINUE };

static enum default_action default_action(int sig) {
    switch (sig) {
    case SIGCHLD: case SIGURG: case SIGWINCH: return ACT_IGNORE;
    case SIGCONT: return ACT_CONTINUE;
    case SIGSTOP: case SIGTSTP: case SIGTTIN: case SIGTTOU: return ACT_STOP;
    default: return ACT_END;
    }
}

bool thread_signal(int id, int sig) {
    if (sig <= 0 || sig >= NSIG) return false;
    bool found = false, kill = false, go = false;
    struct child_status *continued = NULL;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->address_space != 0 && t->state != THREAD_DEAD) {
        found = true;
        uint64_t handler = thread_process(t)->signal_actions[sig].handler;
        bool blocked = (t->signal_mask & SIG_BIT(sig) & ~UNBLOCKABLE) != 0;
        struct run_queue *q = lock_home(t);
        if (sig == SIGCONT || sig == SIGKILL) {
            /* Either one wakes a stopped program, caught or not. */
            __atomic_and_fetch(&t->signals_pending, ~(SIG_BIT(SIGSTOP) | SIG_BIT(SIGTSTP) |
                               SIG_BIT(SIGTTIN) | SIG_BIT(SIGTTOU)), __ATOMIC_SEQ_CST);
            if (t->stopped) {
                t->stopped = false;
                go = true;
                if (t->state == THREAD_BLOCKED) make_ready(t);
                else t->wakeup_pending = true;
                if (sig == SIGCONT && t->status) {
                    continued = t->status;
                    __atomic_add_fetch(&continued->refs, 1, __ATOMIC_ACQ_REL);
                }
            }
        }
        if (default_action(sig) == ACT_STOP) {
            __atomic_and_fetch(&t->signals_pending, ~SIG_BIT(SIGCONT), __ATOMIC_SEQ_CST);
        }
        enum default_action act = default_action(sig);
        if (sig == SIGKILL || (handler == SIG_DFL && act == ACT_END && !blocked && !trace_active(thread_process(t)))) {
            kill = true;                     /* below, without our locks */
        } else if (handler == SIG_IGN ||
                   (handler == SIG_DFL && (act == ACT_IGNORE || act == ACT_CONTINUE))) {
            /* Nothing more to do: the continue (if any) is done. */
        } else {
            __atomic_or_fetch(&t->signals_pending, SIG_BIT(sig), __ATOMIC_SEQ_CST);
            /* In an interruptible wait: end it, so the handler runs now. */
            if (t->interruptible && !blocked) {
                if (t->state == THREAD_BLOCKED) make_ready(t);
                else t->wakeup_pending = true;
            }
        }
        lock_release(&q->lock);
        if (go) thread_members_go(t);
    }
    lock_release(&threads_lock);
    if (continued) process_continued(continued);
    return kill ? thread_kill_signal(id, sig) : found;
}

void thread_stop_self(int sig) {
    struct thread *me = thread_current();
    if (me->kill_pending) return;
    if (sig != SIGSTOP && thread_group_orphaned(thread_process(me)->group, thread_process(me)->sid)) {
        __atomic_and_fetch(&me->signals_pending, ~SIG_BIT(sig), __ATOMIC_SEQ_CST);
        return;                                  /* nobody could let it go on */
    }
    if (me->owner) {
        /* Sent to one thread, but it stops the program: its first thread
           sees to that, and we wait on our way out (thread_check_limits). */
        __atomic_and_fetch(&me->signals_pending, ~SIG_BIT(sig), __ATOMIC_SEQ_CST);
        thread_signal(me->owner->id, SIGSTOP);
        return;
    }
    /* Take the signal and stop in one step, with the lock thread_signal
       holds: a SIGCONT comes before it, and takes the signal back, or after
       it, and finds us stopped. */
    uint64_t flags;
    lock_my_queue(&flags);
    bool still_there = (me->signals_pending & SIG_BIT(sig)) != 0;
    __atomic_and_fetch(&me->signals_pending, ~SIG_BIT(sig), __ATOMIC_SEQ_CST);
    me->stopped = still_there;
    unlock_my_queue(flags);
    if (!still_there) return;
    if (me->status) process_stopped(me->status, sig);
    /* Wait for SIGCONT or SIGKILL; other signals stay pending until then. */
    me->interruptible = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);     /* pairs with thread_kill's check */
    while (me->stopped && !me->kill_pending) thread_block();
    me->interruptible = false;
}

int thread_pgid_of(int id) {
    int found = -1;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD) found = t->group;
    lock_release(&threads_lock);
    return found;
}

int thread_sid_of(int id) {
    int found = -1;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD) found = t->sid;
    lock_release(&threads_lock);
    return found;
}

/* With threads_lock held: has session `sid` a process group `group`? */
static bool group_in_session(int group, int sid) {
    struct thread *t = threads_first;
    do {
        if (t->group == group && t->sid == sid && t->address_space != 0 && t->state != THREAD_DEAD) return true;
        t = t->next;
    } while (t != threads_first);
    return false;
}

bool thread_group_in_session(int group, int sid) {
    lock_acquire(&threads_lock);
    bool found = group_in_session(group, sid);
    lock_release(&threads_lock);
    return found;
}

/* With threads_lock held. */
static bool group_orphaned(int group, int sid) {
    struct thread *t = threads_first;
    do {
        if (t->group == group && t->sid == sid && t->owner == NULL && t->address_space != 0 &&
            t->state != THREAD_DEAD && t->parent_id > 0) {
            struct thread *parent = find_locked(t->parent_id);
            if (parent && parent->state != THREAD_DEAD && parent->sid == sid && parent->group != group) return false;
        }
        t = t->next;
    } while (t != threads_first);
    return true;
}

bool thread_group_orphaned(int group, int sid) {
    lock_acquire(&threads_lock);
    bool orphaned = group_orphaned(group, sid);
    lock_release(&threads_lock);
    return orphaned;
}

void thread_group_lost_parent(int group, int sid) {
    bool stopped = false;
    lock_acquire(&threads_lock);
    struct thread *t = threads_first;
    do {
        if (t->group == group && t->sid == sid && t->stopped && t->state != THREAD_DEAD) stopped = true;
        t = t->next;
    } while (t != threads_first && !stopped);
    if (stopped) stopped = group_orphaned(group, sid);
    lock_release(&threads_lock);
    if (!stopped) return;
    thread_signal_group(group, SIGHUP);
    thread_signal_group(group, SIGCONT);
}

int64_t thread_set_pgid(int id, int pgid, int sid) {
    int64_t result = -ESRCH;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD && t->address_space != 0) {
        bool may = t->sid == sid && t->id != t->sid && (pgid == id || group_in_session(pgid, sid));
        result = may || t->group == pgid ? 0 : -EPERM;      /* it is there already: fine */
        if (may) t->group = pgid;
    }
    lock_release(&threads_lock);
    return result;
}
