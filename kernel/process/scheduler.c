#include <stdbool.h>
#include "thread.h"
#include "thread_internal.h"
#include "fpu.h"
#include "lock.h"
#include "gdt.h"
#include "cpu.h"
#include "lapic.h"
#include "tlb.h"
#include "tsc.h"

/* Which thread runs where: the run queues, the switch from one thread to the
   next, and moving threads between CPUs. */

/* In switch.asm. */
void switch_context(uint64_t *old_rsp, uint64_t new_rsp);

/* ---- Run queues --------------------------------------------------------- */

void queue_add(struct run_queue *q, struct thread *t) {
    t->queue_next = NULL;
    if (q->tail) q->tail->queue_next = t;
    else q->head = t;
    q->tail = t;
    q->length++;
}

/* What t is worth to the scheduler, after being passed over `age` times. */
static int64_t rank_at_age(const struct thread *t, int age) {
    int64_t own = (int64_t)t->nice - age;
    if (t->policy == SCHED_DEADLINE && t->reserve.budget > 0) {
        own = RANK_RESERVED + (int64_t)t->reserve.deadline;
    } else if (t->policy == SCHED_IDLE) {
        /* Halfway through a system call it may hold what another thread
           waits for, a mutex or not: until it is out it counts as an ordinary
           thread that is very nice, and gets its turn. */
        bool in_kernel = t->in_syscall > 0 || t->in_fault > 0 || t->mutexes_held > 0;
        own = in_kernel ? (int64_t)10 - age : RANK_IDLE;
    }
    int64_t lent = __atomic_load_n(&t->lent_rank, __ATOMIC_RELAXED);
    return lent < own ? lent : own;             /* a loan counts if it is more urgent */
}

int64_t thread_rank(const struct thread *t) {
    return rank_at_age(t, 0);
}

/* Enough for any nice value; a SCHED_IDLE thread may be passed over for days. */
#define MOST_PASSED_OVER 1000000

/* Priorities: take the ready thread with the lowest nice value, but age
   the others. Each time a thread is passed over, it counts as one point
   nicer, so a thread at nice 10 behind one at nice 0 still gets a turn
   after 10 of the other's: low priority waits longer, but never forever.
   Among equals the one that has waited longest (nearest the head) wins,
   so threads of one priority still take turns as before. */
static struct thread *queue_take_best(struct run_queue *q, int cpu, uint64_t now, int64_t *rank) {
    struct thread *best = NULL;
    int64_t best_rank = RANK_NONE;
    for (struct thread *t = q->head; t; t = t->queue_next) {
        /* One that may not run here waits for a CPU it may use to take
           it (steal_a_thread, thread_balance). */
        if (!allowed_on(t, cpu)) continue;
        if (t->policy == SCHED_DEADLINE) reserve_refresh(&t->reserve, now);
        int64_t its_rank = rank_at_age(t, t->passed_over);
        if (best == NULL || its_rank < best_rank) {
            best = t;
            best_rank = its_rank;
        }
    }
    if (best == NULL) return NULL;
    queue_remove(q, best);
    for (struct thread *t = q->head; t; t = t->queue_next) {
        if (t->passed_over < MOST_PASSED_OVER) t->passed_over++;
    }
    best->passed_over = 0;
    *rank = best_rank;
    return best;
}

/* Take t out of q. False if it was not in it. */
bool queue_remove(struct run_queue *q, struct thread *t) {
    struct thread **link = &q->head;
    struct thread *previous = NULL;
    while (*link && *link != t) {
        previous = *link;
        link = &(*link)->queue_next;
    }
    if (*link == NULL) return false;
    *link = t->queue_next;
    if (q->tail == t) q->tail = previous;
    q->length--;
    return true;
}

/* Lock the queue that owns thread t's state. t->cpu may change while we
   wait for the lock (another CPU steals it), so check again after. */
struct run_queue *lock_home(struct thread *t) {
    for (;;) {
        int cpu = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);
        struct run_queue *q = &cpus[cpu].queue;
        lock_acquire(&q->lock);
        if (t->cpu == cpu) return q;
        lock_release(&q->lock);
    }
}

/* Lock two queues, lowest CPU number first. Interrupts go off with the
   first; the second is taken with spin_lock only, and released first. */
void lock_pair(int a, int b) {
    if (a > b) { int swap = a; a = b; b = swap; }
    lock_acquire(&cpus[a].queue.lock);
    if (b != a) spin_lock(&cpus[b].queue.lock);
}

void unlock_pair(int a, int b) {
    if (a > b) { int swap = a; a = b; b = swap; }
    if (b != a) spin_unlock(&cpus[b].queue.lock);
    lock_release(&cpus[a].queue.lock);
}

/* Thread t was just added to CPU n's queue, whose lock is held. If n is idle,
   or runs something less urgent, make it look: ourselves at the end of this
   interrupt, another CPU with an IPI.
   "Less urgent" compares with the rank current was picked for, aging
   included: one that had waited long enough for its turn keeps it. */
void poke_cpu(int n, const struct thread *t) {
    struct cpu *c = &cpus[n];
    if (c->current != c->idle) {
        if (!allowed_on(t, n) || thread_rank(t) >= c->current_rank) return;     /* its timer will come */
        c->need_switch = true;
        /* To ourselves too: we may be in a system call, where no end of an
           interrupt is near. This one comes once interrupts are on again. */
        lapic_send_ipi(c->lapic_id, IPI_VECTOR);
        return;
    }
    if (c == cpu_current()) {
        c->need_switch = true;
    } else {
        __atomic_add_fetch(&c->idle_wake, 1, __ATOMIC_RELEASE);   /* wakes mwait */
        lapic_send_ipi(c->lapic_id, IPI_VECTOR);
    }
}

/* CPU n is busy and now has thread t waiting. An idle CPU would steal
   it at its next timer tick, but with its timer stopped (tickless idle)
   that never comes: wake one idle CPU that may run it, so it looks now. */
void wake_a_thief(int n, const struct thread *t) {
    struct cpu *busy = &cpus[n];
    if (busy->current == busy->idle) return;    /* n will run it itself */
    /* Pairs with the fence in idle_main: either we see its timer_stopped,
       or it sees our queue's new length and does not halt. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (int i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        if (c != busy && c->online && c->idle && c->current == c->idle && c->timer_stopped &&
            allowed_on(t, i)) {
            if (c == cpu_current()) {
                c->need_switch = true;
            } else {
                __atomic_add_fetch(&c->idle_wake, 1, __ATOMIC_RELEASE);
                lapic_send_ipi(c->lapic_id, IPI_VECTOR);
            }
            return;
        }
    }
}

/* With c's queue locked: schedule() must look again at `when`. */
static void event_at(struct cpu *c, uint64_t when) {
    if (c->sched_event_tsc == 0 || when < c->sched_event_tsc) c->sched_event_tsc = when;
}

/* Make t ready on its own CPU. Its queue lock must be held. Waking a
   thread where it ran before keeps its data in that CPU's caches.
   If it may not run there any more (its affinity changed), put it on a
   CPU it may use instead: that takes the other queue's lock too, so only
   if it is free now (taking it in the wrong order could deadlock with a
   CPU doing the same the other way round). If not, it waits where it is,
   and steal_a_thread or thread_balance soon moves it. */
void make_ready(struct thread *t) {
    /* Woken before its time (thread_block_timeout): out of the sleepers.
       Their list is its CPU's, whose lock the caller holds. */
    if (t->on_sleepers) sleepers_remove(&cpus[t->cpu].queue, t);
    t->state = THREAD_READY;
    t->ready_tsc = tsc_now();
    if (t->policy == SCHED_DEADLINE) reserve_wake(&t->reserve, t->ready_tsc);
    int to = t->cpu;
    if (!allowed_on(t, to)) {
        int other = least_busy_cpu(usable_cpus(t));
        if (other != to && spin_trylock(&cpus[other].queue.lock)) {
            __atomic_store_n(&t->cpu, other, __ATOMIC_RELEASE);
            queue_add(&cpus[other].queue, t);
            cpus[other].moved_in++;
            spin_unlock(&cpus[other].queue.lock);
            poke_cpu(other, t);
            return;
        }
    }
    queue_add(&cpus[to].queue, t);
    if (t->policy == SCHED_DEADLINE && t->reserve.budget <= 0) {
        /* Its budget comes back later. (Another CPU arms its timer for that
           at its next tick.) */
        event_at(&cpus[to], t->reserve.deadline);
        if (&cpus[to] == cpu_current()) lapic_timer_arm();
    }
    poke_cpu(to, t);
    wake_a_thief(to, t);
}

/* The CPU with the fewest threads, of those in `allowed`: running ones
   count too. */
int least_busy_cpu(uint64_t allowed) {
    int best = 0, best_load = 1 << 30;
    for (int i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        if (!c->online || c->idle == NULL || !((allowed >> i) & 1)) continue;
        int load = __atomic_load_n(&c->queue.length, __ATOMIC_RELAXED) + (c->current != c->idle);
        if (load < best_load) { best = i; best_load = load; }
    }
    return best;
}

/* ---- Switching ---------------------------------------------------------- */

/* The model-specific registers that hold a program's FS and GS bases (step 45). */
#define MSR_FS_BASE        0xC0000100
#define MSR_KERNEL_GS_BASE 0xC0000102   /* the program's GS base, while in the kernel */

static uint64_t read_msr(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static void write_msr(uint32_t msr, uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

/* Count the time current has run since the last call against its reservation
   and its program's limits. With c's queue locked, on CPU c. */
static void charge(struct cpu *c, uint64_t now) {
    struct thread *t = c->current;
    uint64_t used = now > c->charge_tsc ? now - c->charge_tsc : 0;
    c->charge_tsc = now;
    if (t == c->idle) return;
    if (t->policy == SCHED_DEADLINE) reserve_charge(&t->reserve, used);
    if (t->address_space == 0) return;
    struct thread *p = thread_process(t);
    __atomic_add_fetch(&p->process_tsc, used, __ATOMIC_RELAXED);
    if (p->limit.percent) __atomic_add_fetch(&p->limit.used, used, __ATOMIC_RELAXED);
}

/* With c's queue locked, on CPU c, which is about to run `next`: when does a
   reservation's budget end, or come back? */
static void plan_event(struct cpu *c, const struct thread *next, uint64_t now) {
    uint64_t before = c->sched_event_tsc;
    c->sched_event_tsc = 0;
    if (__atomic_load_n(&c->reserved, __ATOMIC_RELAXED) > 0) {
        if (next->policy == SCHED_DEADLINE) {
            const struct reservation *r = &next->reserve;
            event_at(c, r->budget > 0 ? now + (uint64_t)r->budget : r->deadline);
        }
        for (const struct thread *t = c->queue.head; t; t = t->queue_next) {
            if (t->policy == SCHED_DEADLINE && t->reserve.budget <= 0) event_at(c, t->reserve.deadline);
        }
    }
    if (c->sched_event_tsc != before) lapic_timer_arm();
}

/* The statistics of a switch from old to next. */
static void count_switch(struct cpu *c, struct thread *old, struct thread *next, uint64_t now) {
    c->switches++;
    if (old->state == THREAD_READY) {           /* it did not ask to stop */
        c->preempted++;
        old->preempted++;
    }
    if (next == c->idle) return;
    /* The TSCs of two CPUs may differ by a little: never less than 0. */
    uint64_t wait = now > next->ready_tsc ? now - next->ready_tsc : 0;
    next->switches++;
    next->wait_tsc += wait;
    if (wait > next->worst_wait_tsc) next->worst_wait_tsc = wait;
    c->waits++;
    c->wait_tsc += wait;
    if (wait > c->worst_wait_tsc) c->worst_wait_tsc = wait;
    if (wait > c->recent_wait_tsc) c->recent_wait_tsc = wait;
}

/* Pick the next thread for this CPU and switch to it. Call with THIS CPU's
   queue lock held and interrupts off. It returns in the OLD thread, when
   some CPU switches back to it, holding THAT CPU's queue lock: the lock is
   handed from thread to thread across the switch, as in step 34. */
void schedule(void) {
    struct cpu *c = cpu_current();
    struct thread *old = c->current;
    uint64_t now = tsc_now();
    charge(c, now);
    c->slice_left = TIME_SLICE;     /* whoever runs next gets a full slice */
    c->need_switch = false;

    /* A thread that was only interrupted goes to the back of our queue.
       (The idle thread is never queued.) Other CPUs cannot take it from
       there before we let go of the lock, after its registers are saved. */
    if (old->state == THREAD_RUNNING && old != c->idle) {
        old->state = THREAD_READY;
        old->ready_tsc = now;
        if (allowed_on(old, c->index)) {
            queue_add(&c->queue, old);
        } else {
            /* It may not run here any more. Its registers are not saved
               yet, so no other CPU may see it: park it, and the thread we
               switch to moves it (finish_move). */
            c->moving = old;
        }
    }
    int64_t rank = RANK_NONE;                   /* the idle thread's: anything is more urgent */
    struct thread *next = queue_take_best(&c->queue, c->index, now, &rank);
    if (next == NULL) next = (old->state == THREAD_RUNNING) ? old : c->idle;
    c->current_rank = rank;
    plan_event(c, next, now);
    if (next == old) {
        old->state = THREAD_RUNNING;
        return;
    }

    count_switch(c, old, next, now);
    /* Charge the old thread for its time on this CPU. */
    old->run_tsc += now - c->switch_tsc;
    if (old == c->idle) c->idle_tsc += now - c->switch_tsc;
    if (old == c->idle && c->halt_start) {
        /* The interrupt that ended a halt is switching away from the idle
           thread before idle_halt can count it: count it here. */
        c->halted_tsc += now - c->halt_start;
        c->halt_start = 0;
    }
    c->switch_tsc = now;

    next->state = THREAD_RUNNING;
    c->current = next;
    if (next != c->idle) lapic_timer_resume();  /* tickless idle is over: time-slice again */
    /* If this thread is interrupted in user mode, this CPU will switch to
       the top of its own kernel stack. */
    if (next->stack) tss_set_rsp0((uint64_t)next->stack + STACK_SIZE);
    /* Load the next thread's address space, with its PCID (step 44). */
    tlb_switch_to(next);
    /* With FSGSBASE, a program can change its FS and GS bases: they are
       part of what we save and load for it (step 45). In the kernel the
       program's GS base waits in MSR_KERNEL_GS_BASE (swapgs put it there). */
    old->fs_base = read_msr(MSR_FS_BASE);
    old->gs_base = read_msr(MSR_KERNEL_GS_BASE);
    write_msr(MSR_FS_BASE, next->fs_base);
    write_msr(MSR_KERNEL_GS_BASE, next->gs_base);
    /* From here on, functions that start on this CPU use next's canary,
       and the ones in next's stack, which were started with it, check
       against it again when they return (step 40). */
    c->stack_canary = next->stack_canary;
    fpu_switch(old, next);                      /* programs' floating point (item 66) */
    switch_context(&old->rsp, next->rsp);
    /* Back in `old`, perhaps on another CPU: `c` may be the wrong CPU now. */
    finish_move();
}

/* After a switch, with this CPU's queue lock held and interrupts off:
   if schedule() parked the thread we switched away from (it may not run
   here), its registers are saved now, so put it on a CPU it may use.
   That needs two queue locks, taken in order, so let go of ours first. */
void finish_move(void) {
    struct cpu *c = cpu_current();
    struct thread *t = c->moving;
    if (t == NULL) return;
    c->moving = NULL;
    int here = c->index;
    spin_unlock(&c->queue.lock);
    int to = least_busy_cpu(usable_cpus(t));
    lock_pair(here, to);
    /* Still parked? (Killed meanwhile, it is dead and stays in no queue.) */
    if (t->cpu == here && t->state == THREAD_READY) {
        __atomic_store_n(&t->cpu, to, __ATOMIC_RELEASE);
        if (to != here) cpus[to].moved_in++;
        make_ready(t);
    }
    unlock_pair(here, to);
    spin_lock(&c->queue.lock);
}

void thread_yield(void) {
    uint64_t flags;
    lock_my_queue(&flags);
    schedule();
    unlock_my_queue(flags);
}

void scheduler_tick_cpu(void) {
    /* Only this CPU touches its own slice_left and need_switch, and its
       current thread's cpu_ticks, so no lock is needed here. */
    struct cpu *c = cpu_current();
    if (c->current == NULL) return;
    if (c->current == c->idle) {
        c->idle_ticks++;
        return;
    }
    c->current->cpu_ticks++;
    if (thread_process(c->current)->limit.percent) {
        spin_lock(&c->queue.lock);                  /* interrupts are already off */
        charge(c, tsc_now());                       /* thread_check_limits looks right after this */
        spin_unlock(&c->queue.lock);
    }
    if (--c->slice_left <= 0) c->need_switch = true;
}

/* With t's queue locked: its rank changed. If it runs, that is what it runs
   as from now on; if it waits for its turn, that may have come. */
void rank_changed(struct thread *t) {
    struct cpu *c = &cpus[t->cpu];
    if (t->state == THREAD_RUNNING && c->current == t) c->current_rank = thread_rank(t);
    else if (t->state == THREAD_READY) poke_cpu(t->cpu, t);
}

bool thread_lend_rank(struct thread *t, int64_t rank) {
    if (rank >= thread_rank(t)) return false;
    struct run_queue *q = lock_home(t);
    __atomic_store_n(&t->lent_rank, rank, __ATOMIC_RELAXED);
    t->loans++;
    rank_changed(t);
    lock_release(&q->lock);
    return true;
}

void thread_return_rank(void) {
    uint64_t flags;
    lock_my_queue(&flags);
    struct cpu *c = cpu_current();
    __atomic_store_n(&c->current->lent_rank, RANK_NONE, __ATOMIC_RELAXED);
    rank_changed(c->current);
    /* Somebody in the queue may be more urgent now. */
    for (struct thread *t = c->queue.head; t; t = t->queue_next) {
        if (allowed_on(t, c->index) && thread_rank(t) < c->current_rank) {
            poke_cpu(c->index, t);
            break;
        }
    }
    unlock_my_queue(flags);
}

/* ---- Load balancing: idle CPUs steal ------------------------------------ */

/* If another CPU has threads waiting while we have none, take one. Only
   an idle CPU does this, so a busy CPU never stops to look. */
/* With both queues locked: the thread nearest the tail of `from`'s queue
   that may run on CPU `to`. The tail first: the thread that would wait
   longest there, and whose data has probably left that CPU's caches. */
static struct thread *movable_thread(int from, int to) {
    struct thread *pick = NULL;
    for (struct thread *t = cpus[from].queue.head; t; t = t->queue_next) {
        if (allowed_on(t, to)) pick = t;
    }
    return pick;
}

/* With both queues locked: move t from `from`'s queue to `to`'s. */
static void move_queued(struct thread *t, int from, int to) {
    queue_remove(&cpus[from].queue, t);
    __atomic_store_n(&t->cpu, to, __ATOMIC_RELEASE);
    queue_add(&cpus[to].queue, t);
}

bool steal_a_thread(void) {
    struct cpu *me = cpu_current();
    /* The busiest CPU first; if none of its threads may run here, any
       other with threads waiting. */
    int busiest = -1, most = 0;
    for (int i = 0; i < cpu_count; i++) {
        int waiting = __atomic_load_n(&cpus[i].queue.length, __ATOMIC_RELAXED);
        if (&cpus[i] != me && waiting > most) { busiest = i; most = waiting; }
    }
    if (busiest < 0) return false;
    for (int round = -1; round < cpu_count; round++) {
        int from = round < 0 ? busiest : round;
        if (from == me->index || (round >= 0 && from == busiest)) continue;
        if (__atomic_load_n(&cpus[from].queue.length, __ATOMIC_RELAXED) == 0) continue;
        bool stolen = false;
        lock_pair(me->index, from);
        struct thread *t = me->queue.length == 0 ? movable_thread(from, me->index) : NULL;
        if (t) {
            move_queued(t, from, me->index);
            me->steals++;
            stolen = true;
        }
        unlock_pair(me->index, from);
        if (stolen || me->queue.length > 0) return true;
    }
    return false;
}

/* ---- Load balancing: busy CPUs are evened out ------------------------- */

/* A CPU's load: its waiting threads, and the one running (if not idle). */
static int cpu_load(int i) {
    struct cpu *c = &cpus[i];
    return __atomic_load_n(&c->queue.length, __ATOMIC_RELAXED) + (c->current != c->idle);
}

static bool balance_threads = true;
static int imbalance_rounds;

void thread_balance_set(bool on) {
    balance_threads = on;
}

bool thread_balance_on(void) {
    return balance_threads;
}

/* Idle CPUs steal, but a CPU running one thread never looks at a CPU with
   three waiting. Every quarter second the balancer (balance.c) calls
   this: first it moves threads that wait on a CPU they may not run on,
   then, if the busiest CPU has had 2 threads more than the least busy
   for two rounds in a row (so a short burst is left alone), it moves
   one thread between them. */
void thread_balance(void) {
    for (int from = 0; from < cpu_count; from++) {
        struct thread *stuck = NULL;
        for (int tries = 0; tries < 4; tries++) {
            /* Look without the lock; check again under it. */
            stuck = NULL;
            uint64_t flags;
            flags = interrupts_off();
            spin_lock(&cpus[from].queue.lock);
            for (struct thread *t = cpus[from].queue.head; t; t = t->queue_next) {
                if (!allowed_on(t, from)) { stuck = t; break; }
            }
            uint64_t mask = stuck ? usable_cpus(stuck) : 0;
            spin_unlock(&cpus[from].queue.lock);
            interrupts_restore(flags);
            if (stuck == NULL) break;
            int to = least_busy_cpu(mask);
            if (to == from) break;
            lock_pair(from, to);
            /* The same thread, still waiting here, and still unable to? */
            for (struct thread *t = cpus[from].queue.head; t; t = t->queue_next) {
                if (t == stuck && !allowed_on(t, from) && allowed_on(t, to)) {
                    move_queued(t, from, to);
                    cpus[to].moved_in++;
                    poke_cpu(to, t);
                    break;
                }
            }
            unlock_pair(from, to);
        }
    }

    if (!balance_threads) return;
    int busiest = -1, idlest = -1;
    for (int i = 0; i < cpu_count; i++) {
        if (!cpus[i].online || cpus[i].idle == NULL) continue;
        if (busiest < 0 || cpu_load(i) > cpu_load(busiest)) busiest = i;
        if (idlest < 0 || cpu_load(i) < cpu_load(idlest)) idlest = i;
    }
    if (busiest < 0 || cpu_load(busiest) - cpu_load(idlest) < 2) {
        imbalance_rounds = 0;
        return;
    }
    if (++imbalance_rounds < 2) return;
    imbalance_rounds = 0;
    lock_pair(busiest, idlest);
    struct thread *t = cpus[busiest].queue.length > 0 ? movable_thread(busiest, idlest) : NULL;
    if (t) {
        move_queued(t, busiest, idlest);
        cpus[idlest].moved_in++;
        poke_cpu(idlest, t);
    }
    unlock_pair(busiest, idlest);
}

/* Is a thread that we may run waiting in any other CPU's queue? (One that has
   to stay there is no reason to stay awake.) Interrupts are off. */
bool work_elsewhere(void) {
    struct cpu *me = cpu_current();
    for (int i = 0; i < cpu_count; i++) {
        if (&cpus[i] == me || __atomic_load_n(&cpus[i].queue.length, __ATOMIC_RELAXED) == 0) continue;
        spin_lock(&cpus[i].queue.lock);
        bool found = movable_thread(i, me->index) != NULL;
        spin_unlock(&cpus[i].queue.lock);
        if (found) return true;
    }
    return false;
}

void thread_preempt(void) {
    struct cpu *c = cpu_current();
    if (c->current == NULL) return;
    /* Killed while it could not stop (step 36): end it now, unless it
       holds a mutex, which nobody could ever unlock again, or is inside a
       system call (interrupts are on there) or a page fault: it may be
       halfway through changing something, so syscall_dispatch ends it on its
       way out, or the next interrupt after the fault. */
    struct thread *t = c->current;
    if (t->kill_pending && t->mutexes_held == 0 && t->in_syscall == 0 && t->in_fault == 0) thread_exit();
    if (c->need_switch) thread_yield();
}
