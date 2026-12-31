#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "lock.h"
#include "string.h"
#include "cpu.h"
#include "lapic.h"
#include "tsc.h"
#include "inos/errno.h"

/* What a thread asks of the scheduler: its nice value, the CPUs it may use, its
   scheduling class, and how much of a CPU its program may use. */

void drop_reservation(struct thread *t) {        /* its queue is locked */
    if (t->policy != SCHED_DEADLINE) return;
    __atomic_sub_fetch(&cpus[t->reserve.cpu].reserved, t->reserve.share, __ATOMIC_RELAXED);
    t->policy = SCHED_NORMAL;
}

/* ---- CPU affinity ------------------------------------------------------- */

uint64_t cpus_online_mask(void) {
    uint64_t mask = 0;
    for (int i = 0; i < cpu_count; i++) {
        if (cpus[i].online && cpus[i].idle) mask |= (uint64_t)1 << i;
    }
    return mask;
}

/* With threads_lock held, which keeps t from being freed: call change(t, arg)
   with t's queue locked, after which t may run on the CPUs in `usable`. If it
   is on another, it moves. False: it had ended. *yield: the caller is t, and
   must thread_yield to move, once it holds no lock. */
static bool change_and_move(struct thread *t, uint64_t usable, void (*change)(struct thread *t, const void *arg),
                            const void *arg, bool *yield) {
    int from, to;
    for (;;) {
        from = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);
        to = least_busy_cpu(usable);
        lock_pair(from, to);
        if (t->cpu == from) break;
        unlock_pair(from, to);              /* stolen meanwhile: again */
    }
    bool alive = t->state != THREAD_DEAD;
    if (alive) change(t, arg);
    if (alive && allowed_on(t, from)) {
        rank_changed(t);
        if (t->state == THREAD_READY) wake_a_thief(from, t);    /* one that may run it only now? */
    } else if (alive) {
        if (t->state == THREAD_READY && queue_remove(&cpus[from].queue, t)) {
            __atomic_store_n(&t->cpu, to, __ATOMIC_RELEASE);
            queue_add(&cpus[to].queue, t);
            cpus[to].moved_in++;
            poke_cpu(to, t);
        } else if (t->state == THREAD_RUNNING) {
            /* Running on a CPU it may not use: switch it out, and
               schedule() sends it on (finish_move). */
            if (t == cpu_current()->current) {
                *yield = true;
            } else {
                cpus[from].need_switch = true;
                lapic_send_ipi(cpus[from].lapic_id, IPI_VECTOR);
            }
        }
        /* Asleep or blocked: make_ready moves it when it wakes. */
    }
    unlock_pair(from, to);
    return alive;
}

static void change_affinity(struct thread *t, const void *mask) {
    t->affinity = *(const uint64_t *)mask;
}

int thread_set_affinity(int id, uint64_t mask) {
    mask &= cpus_online_mask();
    if (mask == 0) return -EINVAL;
    bool yield = false;
    int result = -ESRCH;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->id >= 0) {
        /* A reservation is kept by one CPU: it must be given up first. (Only
           thread_set_sched makes one, with threads_lock held.) */
        if (t->policy == SCHED_DEADLINE && !((mask >> t->reserve.cpu) & 1)) result = -EBUSY;
        else if (change_and_move(t, t->policy == SCHED_DEADLINE ? usable_cpus(t) : mask, change_affinity, &mask, &yield)) result = 0;
    }
    lock_release(&threads_lock);
    if (yield) thread_yield();
    return result;
}

uint64_t thread_get_affinity(int id) {
    uint64_t mask = 0;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD && t->id >= 0) mask = t->affinity & cpus_online_mask();
    lock_release(&threads_lock);
    return mask;
}

/* ---- Scheduling classes and limits --------------------------------------- */

#define RUNTIME_LEAST_NS 100000ull              /* 0.1 ms: less is lost in switching */
#define PERIOD_LEAST_NS  1000000ull             /* 1 ms */
#define PERIOD_MOST_NS   10000000000ull         /* 10 s */

struct sched_change {
    int policy, nice;
    struct reservation reserve;
};

static void change_sched(struct thread *t, const void *arg) {
    const struct sched_change *s = arg;
    drop_reservation(t);
    t->nice = s->nice;
    t->reserve = s->reserve;                    /* no period yet: the first begins at once */
    t->policy = s->policy;
}

/* With threads_lock held: the CPU in `allowed` with most left to promise, or -1
   if none has `share`. What t has already does not count. */
static int cpu_to_reserve(const struct thread *t, uint64_t allowed, uint32_t share) {
    int best = -1;
    uint32_t best_taken = 0;
    for (int i = 0; i < cpu_count; i++) {
        if (!((allowed >> i) & 1)) continue;
        uint32_t taken = __atomic_load_n(&cpus[i].reserved, __ATOMIC_RELAXED);
        if (t->policy == SCHED_DEADLINE && t->reserve.cpu == i) taken -= t->reserve.share;
        if (best < 0 || taken < best_taken) {
            best = i;
            best_taken = taken;
        }
    }
    return best >= 0 && share <= RESERVE_MOST && best_taken <= RESERVE_MOST - share ? best : -1;
}

int thread_set_sched(int id, const struct sched_attr *a) {
    if (a->nice < -10 || a->nice > 10) return -EINVAL;
    struct sched_change s = { .policy = (int)a->policy, .nice = a->nice };
    if (a->policy == SCHED_DEADLINE) {
        if (a->period_ns < PERIOD_LEAST_NS || a->period_ns > PERIOD_MOST_NS ||
            a->runtime_ns < RUNTIME_LEAST_NS || a->runtime_ns > a->period_ns) return -EINVAL;
        s.reserve.runtime = ns_to_tsc(a->runtime_ns);
        s.reserve.period = ns_to_tsc(a->period_ns);
        s.reserve.share = reserve_share(a->runtime_ns, a->period_ns);
    } else if ((a->policy != SCHED_NORMAL && a->policy != SCHED_IDLE) || a->runtime_ns || a->period_ns) {
        return -EINVAL;
    }
    bool yield = false;
    int result = 0;
    lock_acquire(&threads_lock);                /* one at a time: the shares add up */
    struct thread *t = find_locked(id);
    if (t == NULL || t->state == THREAD_DEAD) {
        result = -ESRCH;
    } else if (a->policy == SCHED_IDLE && t->address_space == 0) {
        result = -EINVAL;                       /* the kernel's own threads: others need them */
    } else {
        uint64_t usable = t->affinity & cpus_online_mask();
        if (a->policy == SCHED_DEADLINE) {
            s.reserve.cpu = cpu_to_reserve(t, usable, s.reserve.share);
            if (s.reserve.cpu < 0) result = -EBUSY;
            else usable = (uint64_t)1 << s.reserve.cpu;
        }
        if (result == 0) {
            uint32_t *reserved = a->policy == SCHED_DEADLINE ? &cpus[s.reserve.cpu].reserved : NULL;
            if (reserved) __atomic_add_fetch(reserved, s.reserve.share, __ATOMIC_RELAXED);
            if (!change_and_move(t, usable, change_sched, &s, &yield)) {
                if (reserved) __atomic_sub_fetch(reserved, s.reserve.share, __ATOMIC_RELAXED);
                result = -ESRCH;
            }
            if (t == thread_current()) yield = true;    /* begin as what it is now */
        }
    }
    lock_release(&threads_lock);
    if (yield) thread_yield();
    return result;
}

int thread_get_sched(int id, struct sched_attr *out) {
    int result = -ESRCH;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD) {
        out->policy = (uint32_t)t->policy;
        out->nice = t->nice;
        if (t->policy == SCHED_DEADLINE) {
            out->runtime_ns = tsc_to_us(t->reserve.runtime) * 1000;
            out->period_ns = tsc_to_us(t->reserve.period) * 1000;
        }
        result = 0;
    }
    lock_release(&threads_lock);
    return result;
}

void thread_inherit_sched(struct thread *child, const struct thread *parent) {
    child->policy = parent->policy == SCHED_IDLE ? SCHED_IDLE : SCHED_NORMAL;
}

int thread_cpu_limit(int id, int percent, bool may_raise) {
    int result = -ESRCH;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->address_space && t->state != THREAD_DEAD) {
        struct thread *p = thread_process(t);
        lock_acquire(&p->limit_lock);
        int now = (int)p->limit.percent;
        result = now;
        if (percent >= 0 && !may_raise && now && (percent == 0 || percent > now)) {
            result = -EPERM;
        } else if (percent >= 0) {
            p->limit.start = tsc_now();
            __atomic_store_n(&p->limit.used, 0, __ATOMIC_RELAXED);
            p->limit.percent = (uint32_t)percent;
        }
        lock_release(&p->limit_lock);
    }
    lock_release(&threads_lock);
    return result;
}

int thread_get_nice(int id) {
    int nice = -1000;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD) nice = t->nice;
    lock_release(&threads_lock);
    return nice;
}

bool thread_set_nice(int id, int nice) {
    if (nice < -10) nice = -10;
    if (nice > 10) nice = 10;
    bool found = false;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD) {
        struct run_queue *q = lock_home(t);
        t->nice = nice;
        rank_changed(t);
        lock_release(&q->lock);
        found = true;
    }
    lock_release(&threads_lock);
    return found;
}
