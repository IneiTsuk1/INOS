#include <stdbool.h>
#include "thread.h"
#include "fpu.h"
#include "lock.h"
#include "heap.h"
#include "string.h"
#include "print.h"
#include "gdt.h"
#include "vmm.h"
#include "cpu.h"
#include "lapic.h"
#include "kstack.h"
#include "canary.h"
#include "tlb.h"
#include "syscall.h"
#include "tsc.h"
#include "profile.h"
#include "process.h"
#include "mmap.h"
#include "nmi.h"
#include "inos/errno.h"
#include "timer.h"

#define STACK_SIZE KSTACK_SIZE        /* 16 KiB, with a guard page below (step 40) */
#define TIME_SLICE 5            /* ticks: 50 ms at 100 Hz */

/* In switch.asm. */
void switch_context(uint64_t *old_rsp, uint64_t new_rsp);

/* Two kinds of lock (step 35):

   - Each CPU's run queue lock (cpus[n].queue.lock) guards that CPU's
     list of ready threads, AND the state of every thread whose `cpu` is
     n: running there, waiting in its queue, asleep or blocked after
     running there. A thread's `cpu` only changes while both the old and
     the new CPU's locks are held.
   - threads_lock guards the list of all threads (for ps, kill, the
     reaper and waking sleepers) and next_id. It never guards a state.

   Order: threads_lock first, then queue locks, and two queue locks in
   the order of their CPU numbers. Taking them in one order everywhere
   means two CPUs can never each hold one and wait for the other. */
static struct lock threads_lock;
LOCK_STATS(threads, &threads_lock, "threads");
static struct thread *first;    /* main: the list starts here, and it never ends */
static struct thread *last;     /* the newest thread in the list */

/* Threads by id, for the calls that name one (kill, signals, wait, nice):
   a hash table of chains, so they need not walk the whole ring. Changed
   with threads_lock held, as the ring is. Ids are never reused. */
#define ID_BUCKETS 256
static struct thread *by_id[ID_BUCKETS];

static void id_insert(struct thread *t) {
    struct thread **bucket = &by_id[(unsigned)t->id % ID_BUCKETS];
    t->id_next = *bucket;
    *bucket = t;
}

static void id_remove(struct thread *t) {
    for (struct thread **link = &by_id[(unsigned)t->id % ID_BUCKETS]; *link; link = &(*link)->id_next) {
        if (*link == t) {
            *link = t->id_next;
            return;
        }
    }
}

/* The thread with this id, dead or alive, or NULL. With threads_lock held. */
static struct thread *find_locked(int id) {
    if (id < 0) return NULL;
    for (struct thread *t = by_id[(unsigned)id % ID_BUCKETS]; t; t = t->id_next) {
        if (t->id == id) return t;
    }
    return NULL;
}
static int next_id;
static uint64_t now_tick;       /* the PIT's tick count */
static bool started;            /* has threads_init run? */

static void idle_main(void *arg);
static uint64_t running_for(const struct thread *t);
static void finish_move(void);
static void add_times(struct thread *t, uint64_t run);
static void sleepers_remove(struct run_queue *q, struct thread *t);

#define ALL_CPUS (~(uint64_t)0)

/* Ended threads not yet freed. The idle threads free them, but a CPU that is
   never idle never gets there: whoever makes a new thread then does it. */
#define MAX_UNREAPED 8
static int unreaped;

static void mark_dead(struct thread *t) {       /* its queue is locked */
    t->state = THREAD_DEAD;
    __atomic_add_fetch(&unreaped, 1, __ATOMIC_RELAXED);
}

/* May thread t run on CPU `cpu` (its affinity)? */
static bool allowed_on(const struct thread *t, int cpu) {
    return (t->affinity >> cpu) & 1;
}

struct thread *thread_current(void) {
    /* kprintf asks before GS is set up: don't read through it then. */
    if (!started) return NULL;
    /* Interrupts off between the two reads: if the timer moved this thread
       to another CPU in between, we would read that CPU's thread. */
    uint64_t flags = interrupts_off();
    struct thread *t = cpu_current()->current;
    interrupts_restore(flags);
    return t;
}

struct thread *process_current(void) {
    struct thread *t = thread_current();
    return t ? thread_process(t) : NULL;
}

/* ---- Run queues --------------------------------------------------------- */

static void queue_add(struct run_queue *q, struct thread *t) {
    t->queue_next = NULL;
    if (q->tail) q->tail->queue_next = t;
    else q->head = t;
    q->tail = t;
    q->length++;
}

/* What t is worth to the scheduler, without aging: a loan counts if it is
   the more urgent one. */
int64_t thread_rank(const struct thread *t) {
    int64_t lent = __atomic_load_n(&t->lent_rank, __ATOMIC_RELAXED);
    return lent < t->nice ? lent : t->nice;
}

/* The same with aging: what decides between ready threads. */
static int64_t aged_rank(const struct thread *t) {
    int64_t lent = __atomic_load_n(&t->lent_rank, __ATOMIC_RELAXED);
    int64_t own = t->nice - (int64_t)t->passed_over;
    return lent < own ? lent : own;
}

/* Priorities: take the ready thread with the lowest nice value, but age
   the others. Each time a thread is passed over, it counts as one point
   nicer, so a thread at nice 10 behind one at nice 0 still gets a turn
   after 10 of the other's: low priority waits longer, but never forever.
   Among equals the one that has waited longest (nearest the head) wins,
   so threads of one priority still take turns as before. */
static bool queue_remove(struct run_queue *q, struct thread *t);

static struct thread *queue_take_best(struct run_queue *q, int cpu, int64_t *rank) {
    struct thread *best = NULL;
    int64_t best_rank = RANK_NONE;
    for (struct thread *t = q->head; t; t = t->queue_next) {
        /* One that may not run here waits for a CPU it may use to take
           it (steal_a_thread, thread_balance). */
        if (!allowed_on(t, cpu)) continue;
        int64_t its_rank = aged_rank(t);
        if (best == NULL || its_rank < best_rank) {
            best = t;
            best_rank = its_rank;
        }
    }
    if (best == NULL) return NULL;
    queue_remove(q, best);
    for (struct thread *t = q->head; t; t = t->queue_next) t->passed_over++;
    best->passed_over = 0;
    *rank = best_rank;
    return best;
}

/* Take t out of q. False if it was not in it. */
static bool queue_remove(struct run_queue *q, struct thread *t) {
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
static struct run_queue *lock_home(struct thread *t) {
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
static void lock_pair(int a, int b) {
    if (a > b) { int swap = a; a = b; b = swap; }
    lock_acquire(&cpus[a].queue.lock);
    if (b != a) spin_lock(&cpus[b].queue.lock);
}

static void unlock_pair(int a, int b) {
    if (a > b) { int swap = a; a = b; b = swap; }
    if (b != a) spin_unlock(&cpus[b].queue.lock);
    lock_release(&cpus[a].queue.lock);
}

/* Thread t was just added to CPU n's queue, whose lock is held. If n is idle,
   or runs something less urgent, make it look: ourselves at the end of this
   interrupt, another CPU with an IPI.
   "Less urgent" compares with the rank current was picked for, aging
   included: one that had waited long enough for its turn keeps it. */
static void poke_cpu(int n, const struct thread *t) {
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

/* CPU n is busy and now has a thread waiting. An idle CPU would steal
   it at its next timer tick, but with its timer stopped (tickless idle)
   that never comes: wake one idle CPU so it looks now. */
static void wake_a_thief(int n) {
    struct cpu *busy = &cpus[n];
    if (busy->current == busy->idle) return;    /* n will run it itself */
    /* Pairs with the fence in idle_main: either we see its timer_stopped,
       or it sees our queue's new length and does not halt. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (int i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        if (c != busy && c->online && c->idle && c->current == c->idle && c->timer_stopped) {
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

static int least_busy_cpu(uint64_t allowed);

/* Make t ready on its own CPU. Its queue lock must be held. Waking a
   thread where it ran before keeps its data in that CPU's caches.
   If it may not run there any more (its affinity changed), put it on a
   CPU it may use instead: that takes the other queue's lock too, so only
   if it is free now (taking it in the wrong order could deadlock with a
   CPU doing the same the other way round). If not, it waits where it is,
   and steal_a_thread or thread_balance soon moves it. */
static void make_ready(struct thread *t) {
    /* Woken before its time (thread_block_timeout): out of the sleepers.
       Their list is its CPU's, whose lock the caller holds. */
    if (t->on_sleepers) sleepers_remove(&cpus[t->cpu].queue, t);
    t->state = THREAD_READY;
    t->ready_tsc = tsc_now();
    int to = t->cpu;
    if (!allowed_on(t, to)) {
        int other = least_busy_cpu(t->affinity);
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
    poke_cpu(to, t);
    wake_a_thief(to);
}

/* The CPU with the fewest threads, of those in `allowed`: running ones
   count too. */
static int least_busy_cpu(uint64_t allowed) {
    int best = 0, best_load = 1 << 30;
    for (int i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        if (!c->online || c->idle == NULL || !((allowed >> i) & 1)) continue;
        int load = __atomic_load_n(&c->queue.length, __ATOMIC_RELAXED) + (c->current != c->idle);
        if (load < best_load) { best = i; best_load = load; }
    }
    return best;
}

/* ---- Creating threads --------------------------------------------------- */

/* Every new thread starts here, on its own stack. */
static void thread_entry(void) {
    /* We arrive from schedule(), holding this CPU's queue lock with
       interrupts off: the old thread's switch is done, so let it go. */
    finish_move();
    spin_unlock(&cpu_current()->queue.lock);
    __asm__ volatile ("sti");
    struct thread *t = thread_current();
    t->entry(t->arg);
    thread_exit();
}

/* Make a thread record and stack. Not in the list yet, and no id. */
static struct thread *new_thread(const char *name, void (*entry)(void *), void *arg) {
    struct thread *t = kmalloc(sizeof(struct thread));
    void *stack = kstack_alloc();           /* not kmalloc: it has a guard page (step 40) */
    if (t == NULL || stack == NULL) {
        kfree(t);
        kstack_free(stack);
        return NULL;
    }
    memset(t, 0, sizeof(*t));
    size_t length = strlen(name);
    if (length > sizeof(t->name) - 1) length = sizeof(t->name) - 1;
    memcpy(t->name, name, length);
    t->entry = entry;
    t->arg = arg;
    t->stack = stack;
    t->cpu = cpu_current()->index;
    t->affinity = ALL_CPUS;
    t->lent_rank = RANK_NONE;
    t->stack_canary = canary_new();       /* its own secret (step 40) */

    /* Build the stack so that switch_context's pops and ret "return" into
       thread_entry. From the top down: a fake return address (never used),
       the address of thread_entry, then 6 zeroed saved registers. */
    uint64_t *sp = (uint64_t *)((uint8_t *)stack + STACK_SIZE);
    *--sp = 0;
    *--sp = (uint64_t)thread_entry;
    for (int i = 0; i < 6; i++) *--sp = 0;     /* rbx, rbp, r12-r15 */
    t->rsp = (uint64_t)sp;
    return t;
}

/* A thread record for the code that is running right now. */
static struct thread *thread_for_running_code(const char *name, int id) {
    struct thread *t = kmalloc(sizeof(struct thread));
    memset(t, 0, sizeof(*t));
    t->id = id;
    memcpy(t->name, name, strlen(name) + 1);
    t->state = THREAD_RUNNING;
    t->cpu = cpu_current()->index;
    t->affinity = ALL_CPUS;
    t->lent_rank = RANK_NONE;
    /* Its functions already put the CPU's canary on the stack: keep it. */
    t->stack_canary = cpu_current()->stack_canary;
    return t;
}

void threads_init(void) {
    struct cpu *c = cpu_current();
    struct thread *t = thread_for_running_code("main", next_id++);
    t->next = t;                /* a list (ring) of one */
    first = last = t;
    id_insert(t);
    /* No stack to set up: main already runs on the stack Limine gave us. */

    /* Each CPU has its own idle thread, in no queue: no other CPU may run it. */
    c->idle = new_thread("idle", idle_main, NULL);
    c->idle->id = -1;
    c->slice_left = TIME_SLICE;
    c->start_tsc = c->switch_tsc = tsc_now();
    c->current = t;             /* from now on, the scheduler is working */
    started = true;
}

void threads_run_ap(void) {
    /* The code running now (ap_main, on the stack smp_init gave this CPU)
       becomes this CPU's idle thread. Its stack is the CPU's, not ours to free. */
    struct cpu *c = cpu_current();
    struct thread *t = thread_for_running_code("idle", -1);
    c->idle = t;
    c->slice_left = TIME_SLICE;
    c->start_tsc = c->switch_tsc = tsc_now();
    c->current = t;
    idle_main(NULL);
    __builtin_unreachable();
}

struct thread *thread_create_paused(const char *name, void (*entry)(void *), void *arg) {
    if (__atomic_load_n(&unreaped, __ATOMIC_RELAXED) >= MAX_UNREAPED) thread_reap();
    struct thread *t = new_thread(name, entry, arg);
    if (t == NULL) return NULL;
    t->state = THREAD_NEW;      /* in the list, but in no queue: nobody runs it */
    lock_acquire(&threads_lock);
    t->id = next_id++;
    t->next = last->next;       /* add it after the newest thread */
    last->next = t;
    last = t;
    id_insert(t);
    lock_release(&threads_lock);
    return t;
}

struct thread *thread_create_member(void (*entry)(void *), void *arg) {
    struct thread *me = thread_current();
    struct thread *p = thread_process(me);
    struct thread *t = thread_create_paused(p->name, entry, arg);
    if (t == NULL) return NULL;
    /* What the thread runs on: its process's address space (the same
       CR3 and PCID), and a few things it starts with from its creator. */
    t->address_space = p->address_space;
    t->pcid = p->pcid;
    t->group = p->group;
    t->sid = p->sid;
    t->parent_id = p->parent_id;
    t->uid = p->uid;
    t->euid = p->euid;
    t->gid = p->gid;
    t->egid = p->egid;
    t->prints_for = p->prints_for;
    t->affinity = me->affinity;
    t->nice = me->nice;
    t->signal_mask = me->signal_mask;           /* POSIX: the creator's mask */
    t->times = p->times;
    cpu_times_get(t->times);
    /* Join the process under the threads lock, which thread_kill_members
       holds while it ends them: either it sees this thread, or we see
       that the process is ending and give the thread up. */
    lock_acquire(&threads_lock);
    t->owner = p;
    __atomic_add_fetch(&p->extra_threads, 1, __ATOMIC_SEQ_CST);
    bool ending = p->threads_ending || p->kill_pending || p->state == THREAD_DEAD;
    lock_release(&threads_lock);
    if (ending) {
        thread_discard(t);                      /* the idle thread frees it */
        return NULL;
    }
    return t;
}

void thread_resume(struct thread *t) {
    /* A new thread has no cache to go back to: put it on the CPU with
       the least to do. That is the first half of load balancing. */
    /* A NEW thread is in no queue, so no CPU can steal it: only we
       change its cpu, and we can read it without a lock. */
    int from = t->cpu;
    int to = least_busy_cpu(t->affinity);
    lock_pair(from, to);
    if (t->state == THREAD_NEW && t->cpu == from) {
        t->cpu = to;
        make_ready(t);
    }
    unlock_pair(from, to);
}

void thread_discard(struct thread *t) {
    struct run_queue *q = lock_home(t);
    if (t->state == THREAD_NEW) mark_dead(t);
    lock_release(&q->lock);
}

int thread_create(const char *name, void (*entry)(void *), void *arg) {
    struct thread *t = thread_create_paused(name, entry, arg);
    if (t == NULL) return -1;
    int id = t->id;             /* read it before the thread can run */
    thread_resume(t);
    return id;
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
static void schedule(void) {
    struct cpu *c = cpu_current();
    struct thread *old = c->current;
    uint64_t now = tsc_now();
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
    struct thread *next = queue_take_best(&c->queue, c->index, &rank);
    if (next == NULL) next = (old->state == THREAD_RUNNING) ? old : c->idle;
    c->current_rank = rank;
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
static void finish_move(void) {
    struct cpu *c = cpu_current();
    struct thread *t = c->moving;
    if (t == NULL) return;
    c->moving = NULL;
    int here = c->index;
    spin_unlock(&c->queue.lock);
    int to = least_busy_cpu(t->affinity);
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

/* Take this CPU's queue lock, with interrupts off (saved in *flags). */
static void lock_my_queue(uint64_t *flags) {
    *flags = interrupts_off();
    spin_lock(&cpu_current()->queue.lock);
}

/* Let go of the queue lock we got back after schedule(): the lock of the
   CPU we are on NOW, which may not be the one we locked before. */
static void unlock_my_queue(uint64_t flags) {
    spin_unlock(&cpu_current()->queue.lock);
    interrupts_restore(flags);
}

void thread_yield(void) {
    uint64_t flags;
    lock_my_queue(&flags);
    schedule();
    unlock_my_queue(flags);
}

/* The earliest alarm() of any thread, in PIT ticks (0: none), so the
   PIT's tick only walks the threads when one is due. Guarded by
   threads_lock. */
static uint64_t next_alarm_tick;

void thread_set_alarm(struct thread *t, uint64_t tick) {
    lock_acquire(&threads_lock);
    t->alarm_tick = tick;
    if (tick && (next_alarm_tick == 0 || tick < next_alarm_tick)) next_alarm_tick = tick;
    lock_release(&threads_lock);
}

void scheduler_tick(uint64_t now) {
    if (cpu_current()->current == NULL) return;    /* threads_init has not run yet */
    now_tick = now;
    /* Sleeping threads are woken by their own CPU's timer, on time
       (thread_wake_sleepers). Here only alarms remain. */
    spin_lock(&threads_lock);                       /* interrupts are already off */
    if (next_alarm_tick == 0 || now < next_alarm_tick) {
        spin_unlock(&threads_lock);
        return;
    }
    next_alarm_tick = 0;
    struct thread *t = first;
    do {
        /* alarm(): SIGALRM is due. Only a handled (or blocked) SIGALRM
           waits in signals_pending; the default action ends the program
           on its way back to user mode (signal_deliver), so it is pending
           too. A thread asleep in pause() is woken for it. */
        if (t->alarm_tick && now >= t->alarm_tick && t->state != THREAD_DEAD) {
            t->alarm_tick = 0;
            struct run_queue *q = lock_home(t);
            if (thread_process(t)->signal_actions[SIGALRM].handler != SIG_IGN) {
                __atomic_or_fetch(&t->signals_pending, SIG_BIT(SIGALRM), __ATOMIC_SEQ_CST);
                if (t->interruptible && !(t->signal_mask & SIG_BIT(SIGALRM))) {
                    if (t->state == THREAD_BLOCKED) make_ready(t);
                    else t->wakeup_pending = true;
                }
            }
            lock_release(&q->lock);
        }
        if (t->alarm_tick && t->state != THREAD_DEAD &&
            (next_alarm_tick == 0 || t->alarm_tick < next_alarm_tick)) {
            next_alarm_tick = t->alarm_tick;        /* still to come */
        }
        t = t->next;
    } while (t != first);
    spin_unlock(&threads_lock);
}

/* ---- Sleeping ------------------------------------------------------------ */

/* With q's lock held: put t in q's sleepers, soonest first. */
static void sleepers_add(struct run_queue *q, struct thread *t) {
    t->on_sleepers = true;
    struct thread **link = &q->sleepers;
    while (*link && (*link)->wake_tsc <= t->wake_tsc) link = &(*link)->sleep_next;
    t->sleep_next = *link;
    *link = t;
    q->next_wake_tsc = q->sleepers->wake_tsc;
}

/* With q's lock held: take t out of q's sleepers, if it is there. */
static void sleepers_remove(struct run_queue *q, struct thread *t) {
    if (!t->on_sleepers) return;
    t->on_sleepers = false;
    for (struct thread **link = &q->sleepers; *link; link = &(*link)->sleep_next) {
        if (*link == t) {
            *link = t->sleep_next;
            t->sleep_next = NULL;
            break;
        }
    }
    q->next_wake_tsc = q->sleepers ? q->sleepers->wake_tsc : 0;
}

/* From this CPU's timer interrupt: wake every sleeper here that is due. */
void thread_wake_sleepers(uint64_t now) {
    struct cpu *c = cpu_current();
    if (c->current == NULL) return;
    spin_lock(&c->queue.lock);                      /* interrupts are already off */
    while (c->queue.sleepers && c->queue.sleepers->wake_tsc <= now) {
        struct thread *t = c->queue.sleepers;
        c->queue.sleepers = t->sleep_next;
        t->sleep_next = NULL;
        t->on_sleepers = false;
        if (t->state == THREAD_SLEEPING) {
            make_ready(t);
            c->sleep_wakes++;
        } else if (t->state == THREAD_BLOCKED) {    /* thread_block_timeout: time is up */
            t->timed_out = true;
            make_ready(t);
        }
    }
    c->queue.next_wake_tsc = c->queue.sleepers ? c->queue.sleepers->wake_tsc : 0;
    spin_unlock(&c->queue.lock);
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
    if (--c->slice_left <= 0) c->need_switch = true;
}

/* Sleep at least `ns` nanoseconds. The thread goes in its CPU's list of
   sleepers, and that CPU's timer is armed for the first of them, so it
   wakes when its time comes, not at the next 10 ms tick after. */
void thread_sleep_ns(uint64_t ns) {
    if (tsc_per_ms == 0) {                      /* too early in boot: no TSC rate yet */
        timer_sleep((ns + 999999) / 1000000);
        return;
    }
    uint64_t flags;
    lock_my_queue(&flags);
    struct cpu *c = cpu_current();
    struct thread *t = c->current;
    /* Killed on the way here (kill_locked could not end it then): only a
       short sleep, so that it gets to its end soon. */
    if (t->kill_pending && ns > 1000000) ns = 1000000;
    t->wake_tsc = tsc_now() + ns_to_tsc(ns);
    t->state = THREAD_SLEEPING;
    sleepers_add(&c->queue, t);
    lapic_timer_arm();                          /* perhaps sooner than it was */
    schedule();
    unlock_my_queue(flags);
}

void thread_sleep(uint64_t ms) {
    thread_sleep_ns(ms * 1000000);
}

bool thread_block_timeout(uint64_t ns) {
    if (tsc_per_ms == 0) return false;
    uint64_t flags;
    lock_my_queue(&flags);
    struct cpu *c = cpu_current();
    struct thread *t = c->current;
    t->timed_out = false;
    if (t->wakeup_pending) {
        t->wakeup_pending = false;              /* the wake-up already came */
    } else {
        t->wake_tsc = tsc_now() + ns_to_tsc(ns);
        t->state = THREAD_BLOCKED;
        sleepers_add(&c->queue, t);
        lapic_timer_arm();
        schedule();
    }
    unlock_my_queue(flags);
    return !t->timed_out;
}

void thread_block(void) {
    uint64_t flags;
    lock_my_queue(&flags);
    struct thread *t = cpu_current()->current;
    if (t->wakeup_pending) {
        t->wakeup_pending = false;      /* the wake-up already came: don't wait */
    } else {
        t->state = THREAD_BLOCKED;
        schedule();
    }
    unlock_my_queue(flags);
}

bool thread_interrupted(void) {
    struct thread *t = thread_current();
    return t->kill_pending || thread_signal_pending(t);
}

bool thread_block_interruptible(void) {
    struct thread *t = thread_current();
    t->interruptible = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);     /* pairs with thread_kill's check */
    if (!thread_interrupted()) thread_block();
    t->interruptible = false;
    return !thread_interrupted();
}

void wait_queue_add(struct wait_queue *q, struct thread *t) {
    t->wait_queue_next = q->first;
    q->first = t;
}

void wait_queue_remove(struct wait_queue *q, struct thread *t) {
    for (struct thread **link = &q->first; *link; link = &(*link)->wait_queue_next) {
        if (*link == t) {
            *link = t->wait_queue_next;
            return;
        }
    }
}

bool wait_queue_sleep(struct wait_queue *q, struct lock *lock) {
    struct thread *me = thread_current();
    wait_queue_add(q, me);
    lock_release(lock);
    bool ok = thread_block_interruptible();
    lock_acquire(lock);
    wait_queue_remove(q, me);
    return ok;
}

void wait_queue_wake_all(struct wait_queue *q) {
    /* They stay in the queue: each takes itself out when it runs. */
    for (struct thread *t = q->first; t; t = t->wait_queue_next) thread_unblock(t);
}

/* With t's queue locked: its rank changed. If it runs, that is what it runs
   as from now on; if it waits for its turn, that may have come. */
static void rank_changed(struct thread *t) {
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

void thread_unblock(struct thread *t) {
    struct run_queue *q = lock_home(t);
    if (t->state == THREAD_BLOCKED) {
        make_ready(t);
    } else if (t->state != THREAD_DEAD) {
        /* It has not blocked yet: leave it a note (step 34). */
        t->wakeup_pending = true;
    }
    lock_release(&q->lock);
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

static bool steal_a_thread(void) {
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
            uint64_t mask = stuck ? stuck->affinity : 0;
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
    if (__atomic_load_n(&t->extra_threads, __ATOMIC_SEQ_CST) > 0) return mutex_trylock(&t->vm_mutex);
    return __atomic_load_n(&t->in_syscall, __ATOMIC_SEQ_CST) == 0 &&
           __atomic_load_n(&t->in_fault, __ATOMIC_SEQ_CST) == 0;
}

struct thread *thread_reclaim_next(int after) {
    struct thread *me = process_current(), *found = NULL;
    lock_acquire(&threads_lock);
    struct thread *start = find_locked(after);
    struct thread *begin = start ? start->next : first, *t = begin;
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

void thread_reclaim_end(struct thread *t) {
    mutex_count_down(thread_current());
    if (__atomic_load_n(&t->vm_mutex.owner, __ATOMIC_ACQUIRE) == thread_current()) mutex_unlock(&t->vm_mutex);
    __atomic_store_n(&t->reclaim_busy, 0, __ATOMIC_SEQ_CST);
}

void thread_reclaim_wait(struct thread *t) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (__atomic_load_n(&t->reclaim_busy, __ATOMIC_SEQ_CST)) thread_sleep(1);
}

/* ---- CPU affinity ------------------------------------------------------- */

uint64_t cpus_online_mask(void) {
    uint64_t mask = 0;
    for (int i = 0; i < cpu_count; i++) {
        if (cpus[i].online && cpus[i].idle) mask |= (uint64_t)1 << i;
    }
    return mask;
}

int thread_set_affinity(int id, uint64_t mask) {
    mask &= cpus_online_mask();
    if (mask == 0) return -EINVAL;
    bool yield = false;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t == NULL || t->state == THREAD_DEAD || t->id < 0) {
        lock_release(&threads_lock);
        return -ESRCH;
    }
    /* The threads lock keeps t from being freed; its queue lock guards
       where it is. Waiting in a queue it may no longer use: move it now. */
    for (;;) {
        int from = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);
        int to = least_busy_cpu(mask);
        lock_pair(from, to);
        if (t->cpu != from) {               /* stolen meanwhile: again */
            unlock_pair(from, to);
            continue;
        }
        t->affinity = mask;
        if (!allowed_on(t, from)) {
            if (t->state == THREAD_READY && queue_remove(&cpus[from].queue, t)) {
                __atomic_store_n(&t->cpu, to, __ATOMIC_RELEASE);
                queue_add(&cpus[to].queue, t);
                cpus[to].moved_in++;
                poke_cpu(to, t);
            } else if (t->state == THREAD_RUNNING) {
                /* Running on a CPU it may not use: switch it out, and
                   schedule() sends it on (finish_move). */
                if (t == cpu_current()->current) {
                    yield = true;
                } else {
                    cpus[from].need_switch = true;
                    lapic_send_ipi(cpus[from].lapic_id, IPI_VECTOR);
                }
            }
            /* Asleep or blocked: make_ready moves it when it wakes. */
        }
        unlock_pair(from, to);
        break;
    }
    lock_release(&threads_lock);
    if (yield) thread_yield();
    return 0;
}

uint64_t thread_get_affinity(int id) {
    uint64_t mask = 0;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD && t->id >= 0) mask = t->affinity & cpus_online_mask();
    lock_release(&threads_lock);
    return mask;
}

/* ---- Ending threads ----------------------------------------------------- */

/* Free the stacks and records of finished threads. */
void thread_reap(void) {
    struct thread *dead = NULL;
    lock_acquire(&threads_lock);
    struct thread *prev = first;        /* first is main, which never ends */
    struct thread *t = first->next;
    while (t != first) {
        struct thread *following = t->next;
        bool is_dead = false;
        /* A program's first thread stays until its other threads are
           freed: they use its address space, files and record. */
        if (t->state == THREAD_DEAD && !__atomic_load_n(&t->reclaim_busy, __ATOMIC_SEQ_CST) &&
            __atomic_load_n(&t->extra_threads, __ATOMIC_SEQ_CST) == 0) {
            /* thread_exit holds its CPU's queue lock until it has switched
               away, so once we get that lock it is off its CPU for good.
               (One whose pages are being taken waits for the next round.) */
            struct run_queue *q = lock_home(t);
            is_dead = t->state == THREAD_DEAD;
            lock_release(&q->lock);
        }
        if (is_dead) {
            prev->next = following;             /* unlink it from the list */
            if (last == t) last = prev;
            id_remove(t);
            __atomic_sub_fetch(&unreaped, 1, __ATOMIC_RELAXED);
            t->next = dead;                     /* and keep it for below */
            dead = t;
        } else {
            prev = t;
        }
        t = following;
    }
    lock_release(&threads_lock);

    while (dead) {
        struct thread *following = dead->next;
        syscall_put_borrowed(dead);             /* files a call it never ended was using */
        if (dead->owner == NULL) {              /* the process itself goes */
            if (dead->address_space) vmm_free_address_space(dead->address_space);
            if (dead->pcid) pcid_free(dead->pcid);  /* step 44 */
            syscall_close_all(dead);            /* files and sockets left open (step 51) */
            process_forget_children(dead);      /* its children's records */
            vm_forget(dead);                    /* its mmap regions */
            process_ended(dead->status);        /* ended before it ever ran (discarded) */
            kfree(dead->input);                 /* piped input it did not read */
        } else {
            /* One of a program's threads: its process may go now. */
            __atomic_sub_fetch(&dead->owner->extra_threads, 1, __ATOMIC_SEQ_CST);
        }
        cpu_times_put(dead->times);             /* never ran to its end */
        kfree(dead->start_frame);               /* NULL once it has run */
        kstack_free(dead->stack);
        kfree(dead);
        dead = following;
    }
}

/* Is a thread waiting in any other CPU's queue? */
static bool work_elsewhere(void) {
    struct cpu *me = cpu_current();
    for (int i = 0; i < cpu_count; i++) {
        if (&cpus[i] != me && __atomic_load_n(&cpus[i].queue.length, __ATOMIC_RELAXED) > 0) return true;
    }
    return false;
}

/* How an idle CPU waits. hlt stops it until an interrupt. mwait (where
   CPUID says the CPU has MONITOR/MWAIT) also stops it, and real CPUs can
   use it to enter deeper power-saving states; it also wakes when another
   CPU writes the watched line (idle_wake), which poke_cpu does before its
   IPI. The IPI stays: some CPUs (and QEMU) only wake mwait by interrupt. */
static bool use_mwait;
static bool have_mwait;

void idle_init(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    have_mwait = (ecx & (1u << 3)) != 0;        /* CPUID.1:ECX.MONITOR */
    use_mwait = have_mwait;
}

bool idle_set_mwait(bool on) {
    if (on && !have_mwait) return false;
    use_mwait = on;
    return true;
}

bool idle_mwait(void) {
    return use_mwait;
}

bool idle_have_mwait(void) {
    return have_mwait;
}

/* Halt until an interrupt (or a write to idle_wake), with interrupts off
   on entry and on again afterwards; count the time. */
static void idle_halt(struct cpu *c) {
    uint64_t start = tsc_now();
    c->halt_start = start;
    if (use_mwait) {
        __asm__ volatile ("monitor" : : "a"(&c->idle_wake), "c"(0), "d"(0));
        /* A wake written after the last look but before monitor would be
           missed: look once more now that the line is watched. */
        if (c->queue.length == 0 && !c->need_switch) {
            __asm__ volatile ("sti; mwait" : : "a"(0), "c"(0));   /* hint 0: C1 */
        } else {
            __asm__ volatile ("sti");
        }
    } else {
        __asm__ volatile ("sti; hlt");
    }
    uint64_t flags = interrupts_off();          /* schedule() may have counted it already */
    if (c->halt_start) c->halted_tsc += tsc_now() - c->halt_start;
    c->halt_start = 0;
    c->halts++;
    interrupts_restore(flags);
}

/* The idle thread: tidy up, look for work, and sleep until an interrupt. */
static void idle_main(void *arg) {
    (void)arg;
    for (;;) {
        thread_reap();
        if (cpu_current()->queue.length > 0 || steal_a_thread()) {
            thread_yield();             /* run what is in our queue now */
            continue;
        }
        /* Nothing to do: stop the timer (lapic.c, tickless idle) and halt
           until an interrupt. Interrupts are off from the last check until
           hlt, and "sti; hlt" lets none in between: an IPI that comes
           after the check wakes the hlt instead of being missed. The
           profiler wants idle samples, so the timer runs while it does. */
        __asm__ volatile ("cli");
        if (cpu_current()->queue.length == 0) {
            if (profile_running() || watchdog_needs_tick(cpu_current()->index)) lapic_timer_resume();
            else lapic_timer_stop();
        }
        /* A thread made ready on a busy CPU just now, before it could
           see our timer stopped? Then look again instead of halting. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (work_elsewhere()) {
            __asm__ volatile ("sti");
            continue;
        }
        idle_halt(cpu_current());
    }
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

void thread_exit(void) {
    struct thread *me = thread_current();
    /* A program's first thread ends: so do its other threads. */
    if (me->owner == NULL && __atomic_load_n(&me->extra_threads, __ATOMIC_SEQ_CST) > 0) {
        thread_kill_members(me);
    }
    /* From here its address space is ours to change (vm_sync_all): count
       ourselves in, as a system call does, so swap leaves it alone. */
    __atomic_add_fetch(&me->in_syscall, 1, __ATOMIC_SEQ_CST);
    if (me->address_space) thread_reclaim_wait(me);
    /* Shared file mappings: write back what the program wrote, while its
       address space is still there and this thread can still sleep. */
    if (me->address_space && me->areas) vm_sync_all(me);
    /* Spawned by another program? Tell the parent (its wait wakes up). */
    int sig = thread_killed_by(me);
    if (sig) {                                  /* killed: 128 + the signal, as shells say */
        if (me->exit_code) *me->exit_code = 128 + sig;
        if (me->status) me->status->signal = sig;
    }
    if (me->group_exiting) {                    /* another thread called exit() */
        if (me->exit_code) *me->exit_code = me->group_exit_code;
        if (me->status) me->status->signal = 0;
    }
    {
        uint64_t flags = interrupts_off();      /* running_for reads this CPU */
        uint64_t run = me->run_tsc + running_for(me);
        interrupts_restore(flags);
        add_times(me, run);
    }
    /* Close its files before its parent hears of the end: who waited for it
       may count on its pipes, channels and names being gone. The idle thread
       does the rest, but on a busy machine that can take for ever. */
    syscall_put_borrowed(me);
    if (me->owner == NULL && me->address_space) syscall_close_all(me);
    struct child_status *status = me->status;
    me->status = NULL;
    if (status) status->pgid = me->group;
    process_ended(status);
    __asm__ volatile ("cli");
    spin_lock(&cpu_current()->queue.lock);
    mark_dead(cpu_current()->current);
    schedule();
    for (;;) __asm__ volatile ("hlt");   /* never reached: nobody runs a dead thread */
}

bool thread_exists(int id) {
    lock_acquire(&threads_lock);
    bool found = false;
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD) found = true;
    lock_release(&threads_lock);
    return found;
}

/* POSIX's rule for kill (item 71): root may signal anything; anyone else
   only a process whose real or effective user id is theirs. */
static bool may_act_on_locked(const struct thread *me, struct thread *t) {
    const struct thread *p = thread_process(t);
    if ((me->denied & DENY_PROCESSES) && p != me && p->parent_id != me->id) return false;
    return me->euid == 0 || me->uid == p->uid || me->uid == p->euid ||
           me->euid == p->uid || me->euid == p->euid;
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

int thread_signal_group_checked(int group, int sig, bool *denied) {
    struct thread *me = process_current();
    int ids[64], count = 0;
    *denied = false;
    lock_acquire(&threads_lock);
    struct thread *t = first;
    do {
        if (t->group == group && t->address_space != 0 && t->state != THREAD_DEAD && count < 64) {
            if (me == NULL || may_act_on_locked(me, t)) ids[count++] = t->id;
            else *denied = true;
        }
        t = t->next;
    } while (t != first);
    lock_release(&threads_lock);
    int sent = 0;
    for (int i = 0; i < count; i++) sent += sig == 0 ? 1 : thread_signal(ids[i], sig);
    return sent;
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
    /* Its time slice ended in the middle of a system call or a page fault: it
       may hold memory that nobody else knows of. */
    bool halfway = t->state == THREAD_READY && (t->in_syscall > 0 || t->in_fault > 0);
    if (t->interruptible || t->state == THREAD_RUNNING || t->mutexes_held > 0 || t->waiting_for_mutex || halfway) {
        /* Running on another CPU, holding a mutex (step 36), in a mutex's
           line of waiters, or halfway: it cannot just vanish. It ends itself
           at an interrupt or the end of its call, once it holds no mutex. */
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
    struct thread *t = first;
    do {
        struct child_status *none = NULL;    /* only a process has a record */
        if (t->owner == p) kill_locked(t, SIGKILL, &none);
        t = t->next;
    } while (t != first);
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
    bool found = false, kill = false;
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
        if (sig == SIGKILL || (handler == SIG_DFL && act == ACT_END && !blocked)) {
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
    }
    lock_release(&threads_lock);
    if (continued) process_continued(continued);
    return kill ? thread_kill_signal(id, sig) : found;
}

void thread_stop_self(int sig) {
    struct thread *me = thread_current();
    if (me->kill_pending) return;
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

bool thread_set_pgid(int id, int pgid) {
    bool found = false;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD && t->address_space != 0) {
        t->group = pgid;
        found = true;
    }
    lock_release(&threads_lock);
    return found;
}

int thread_get_nice(int id) {
    int nice = -1000;
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->state != THREAD_DEAD) nice = t->nice;
    lock_release(&threads_lock);
    return nice;
}

int thread_signal_group(int group, int sig) {
    int ids[64], count = 0;
    lock_acquire(&threads_lock);
    struct thread *t = first;
    do {
        if (t->group == group && t->address_space != 0 && t->state != THREAD_DEAD && count < 64) {
            ids[count++] = t->id;
        }
        t = t->next;
    } while (t != first);
    lock_release(&threads_lock);
    int sent = 0;
    for (int i = 0; i < count; i++) sent += thread_signal(ids[i], sig);
    return sent;
}

int threads_alive(void) {
    lock_acquire(&threads_lock);
    int count = 0;
    struct thread *t = first;
    do {
        if (t->state != THREAD_DEAD) count++;
        t = t->next;
    } while (t != first);
    lock_release(&threads_lock);
    return count;
}

/* Write `value` right-aligned in `width` characters at `out` (no '\0'). */
static void write_number(char *out, int width, int value) {
    char digits[12];
    int n = 0;
    unsigned v = value < 0 ? 0 : (unsigned)value;
    do digits[n++] = (char)('0' + v % 10); while ((v /= 10) && n < 11);
    for (int i = 0; i < width; i++) out[i] = i < width - n ? ' ' : digits[width - 1 - i];
}

void thread_list(void) {
    /* Padded by hand to the width of "running on CPU N": kprintf has no %-16s. */
    static const char *names[] = { "ready on CPU ", "running on CPU ", "sleeping        ",
                                   "blocked         ", "dead            ", "new             " };
    lock_acquire(&threads_lock);        /* keep the list still while we walk it */
    kprintf("  id  parent group  state                 CPU time  priority    memory  name\n");
    struct thread *t = first;
    do {
        uint64_t ms = tsc_to_us(t->run_tsc + running_for(t)) / 1000;
        /* Memory: the pages mapped in a program's address space now (pages
           fork shares count for each). Kernel threads have none of their own. */
        char mem[16] = "        -";
        if (t->address_space) {
            uint64_t kib = t->resident_pages * 4;
            char digits[20];
            int n = 0;
            do digits[n++] = (char)('0' + kib % 10); while ((kib /= 10) && n < 12);
            int at = 0;
            for (int pad = 5 - n; pad > 0; pad--) mem[at++] = ' ';
            while (n > 0) mem[at++] = digits[--n];
            memcpy(mem + at, " KiB", 5);
        }
        /* Parent and group: "-" for kernel threads and what the shell started. */
        char family[16] = "     -     -";
        if (t->parent_id > 0) write_number(family, 6, t->parent_id);
        if (t->address_space) write_number(family + 6, 6, t->group);
        if (t->state == THREAD_RUNNING || t->state == THREAD_READY) {
            kprintf("  %2d  %s  %s%d%s  %6lu ms  nice %3d  %s  %s\n", t->id, family, names[t->state],
                    t->cpu, t->state == THREAD_READY ? "  " : "", ms, t->nice, mem, t->name);
        } else {
            kprintf("  %2d  %s  %s  %6lu ms  nice %3d  %s  %s\n", t->id, family, names[t->state], ms,
                    t->nice, mem, t->name);
        }
        t = t->next;
    } while (t != first);
    lock_release(&threads_lock);
}

void thread_list_canaries(void) {
    lock_acquire(&threads_lock);
    struct thread *t = first;
    do {
        if (t->state != THREAD_DEAD) {
            kprintf("  %2d  %016lx  %s\n", t->id, t->stack_canary, t->name);
        }
        t = t->next;
    } while (t != first);
    lock_release(&threads_lock);
    for (int i = 0; i < cpu_count; i++) {      /* idle threads are not in the list */
        kprintf("  --  %016lx  idle (CPU %d)\n", cpus[i].idle->stack_canary, i);
    }
}

void thread_running_on(int cpu, char *name) {
    lock_acquire(&cpus[cpu].queue.lock);    /* so the thread cannot end while we copy */
    struct thread *t = cpus[cpu].current;
    const char *from = t ? t->name : "-";
    size_t length = strlen(from);
    memcpy(name, from, length + 1);     /* names are at most 15 characters */
    lock_release(&cpus[cpu].queue.lock);
}

/* ---- For top --------------------------------------------------------------- */

/* Time since `t` last got its CPU, if it is running now. */
static uint64_t running_for(const struct thread *t) {
    if (t->state != THREAD_RUNNING) return 0;
    const struct cpu *c = &cpus[t->cpu];
    uint64_t since = __atomic_load_n(&c->switch_tsc, __ATOMIC_RELAXED);
    if (c->current != t) return 0;
    uint64_t now = tsc_now();
    return now > since ? now - since : 0;
}

int thread_snapshot(struct thread_info *out, int max) {
    int n = 0;
    lock_acquire(&threads_lock);
    struct thread *t = first;
    do {
        if (t->state != THREAD_DEAD && n < max) {
            struct thread_info *i = &out[n++];
            i->id = t->id;
            memcpy(i->name, t->name, sizeof(i->name));
            i->state = t->state;
            i->cpu = t->cpu;
            i->nice = t->nice;
            i->run_tsc = t->run_tsc + running_for(t);
            i->parent = t->parent_id;
            i->group = t->address_space ? t->group : 0;
            i->program = t->address_space != 0;
            const struct thread *p = thread_process(t);
            i->process = p->id;
            i->uid = p->euid;
            i->pages = t->address_space ? p->resident_pages : 0;
            i->switches = t->switches;
            i->preempted = t->preempted;
            i->loans = t->loans;
            i->wait_tsc = t->wait_tsc;
            i->worst_wait_tsc = t->worst_wait_tsc;
        }
        t = t->next;
    } while (t != first);
    lock_release(&threads_lock);
    return n;
}

uint64_t cpu_idle_tsc(int cpu) {
    struct cpu *c = &cpus[cpu];
    uint64_t flags = interrupts_off();
    spin_lock(&c->queue.lock);
    uint64_t idle = c->idle_tsc;
    if (c->current == c->idle) idle += tsc_now() - c->switch_tsc;
    spin_unlock(&c->queue.lock);
    interrupts_restore(flags);
    return idle;
}

void thread_cpu_stats(struct cpu_sched_stats *out) {
    memset(out, 0, (size_t)cpu_count * sizeof(*out));
    lock_acquire(&threads_lock);
    struct thread *t = first;
    do {
        /* Without its queue's lock: it may move meanwhile, but not vanish. */
        struct cpu_sched_stats *s = &out[__atomic_load_n(&t->cpu, __ATOMIC_RELAXED)];
        switch (t->state) {
        case THREAD_READY:    s->ready++; break;
        case THREAD_RUNNING:  s->running = 1; break;
        case THREAD_SLEEPING: s->sleeping++; break;
        case THREAD_BLOCKED:  s->blocked++; break;
        case THREAD_DEAD: case THREAD_NEW: break;
        }
        t = t->next;
    } while (t != first);
    lock_release(&threads_lock);
    for (int i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        struct cpu_sched_stats *s = &out[i];
        if (c->idle == NULL) continue;              /* it never started */
        s->idle_tsc = cpu_idle_tsc(i);
        s->total_tsc = tsc_now() - c->start_tsc;
        if (s->idle_tsc > s->total_tsc) s->idle_tsc = s->total_tsc;
        lock_acquire(&c->queue.lock);
        s->switches = c->switches;
        s->preempted = c->preempted;
        s->waits = c->waits;
        s->wait_tsc = c->wait_tsc;
        s->worst_wait_tsc = c->worst_wait_tsc;
        lock_release(&c->queue.lock);
    }
}

uint64_t cpu_take_recent_wait(int cpu) {
    struct cpu *c = &cpus[cpu];
    lock_acquire(&c->queue.lock);
    uint64_t wait = c->recent_wait_tsc;
    c->recent_wait_tsc = 0;
    lock_release(&c->queue.lock);
    return wait;
}

void cpu_times_get(struct cpu_times *c) {
    if (c) __atomic_add_fetch(&c->refs, 1, __ATOMIC_ACQ_REL);
}

void cpu_times_put(struct cpu_times *c) {
    if (c && __atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(c);
}

/* A program has ended: add its times to its time command's total. */
static void add_times(struct thread *t, uint64_t run) {
    struct cpu_times *c = t->times;
    if (c == NULL) return;
    t->times = NULL;
    __atomic_add_fetch(&c->run_tsc, run, __ATOMIC_RELAXED);
    __atomic_add_fetch(&c->sys_tsc, t->sys_tsc, __ATOMIC_RELAXED);
    __atomic_add_fetch(&c->programs, 1, __ATOMIC_RELEASE);
    cpu_times_put(c);
}

void thread_orphan(int id, int parent) {
    lock_acquire(&threads_lock);
    struct thread *t = find_locked(id);
    if (t && t->parent_id == parent) t->parent_id = 0;
    lock_release(&threads_lock);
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
