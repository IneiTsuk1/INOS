#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fpu.h"
#include "path.h"
#include "inos/abi.h"
#include "lock.h"
#include "log.h"
#include "mutex.h"
#include "reserve.h"

#define MAX_FILES 64             /* open files per process        */
#define ARGS_MAX  64             /* bytes of arguments, with '\0'  */
#define ENV_MAX   512            /* bytes of exported variables    */

struct open_file;                /* defined in open_file.h        */
struct captured;                 /* print.h                       */
struct shell_stage;              /* shell.c                       */

enum thread_state {
    THREAD_READY,       /* waiting for its turn on the CPU */
    THREAD_RUNNING,     /* on the CPU right now            */
    THREAD_SLEEPING,    /* waiting for a time to pass      */
    THREAD_BLOCKED,     /* waiting for an event, such as a key press */
    THREAD_DEAD,        /* finished, waiting to be cleaned up */
    THREAD_NEW,         /* created, but not allowed to run yet (step 34) */
};

/* Signal numbers and SIG_DFL / SIG_IGN come from inos/abi.h. */

/* What a program asked for one signal (sigaction). */
struct signal_action {
    uint64_t handler;               /* SIG_DFL, SIG_IGN, or a user address */
    uint64_t mask;                  /* blocked while it runs (bit sig-1)    */
    uint64_t flags;                 /* SA_...                               */
    uint64_t restorer;              /* the library's code that calls sigreturn */
};

/* For the shell's time command: the CPU time of a program and everything
   it starts, added up as each ends. Counted references: a program it
   started may outlive the wait. */
struct cpu_times {
    int refs;
    uint64_t run_tsc, sys_tsc;  /* TSC ticks, all of them / in the kernel */
    int programs;               /* how many have ended so far */
};

/* Take and drop a reference (NULL is fine). */
void cpu_times_get(struct cpu_times *c);
void cpu_times_put(struct cpu_times *c);

struct thread {
    struct fpu_state fpu;       /* its x87, SSE and AVX state while switched out (fpu.h) */
    bool fpu_used;              /* it has used the FPU: save and load that state */
    uint64_t rsp;               /* saved stack pointer while not running */
    int id;
    char name[16];
    enum thread_state state;
    uint64_t cpu_ticks;         /* timer ticks spent running */
    uint64_t run_tsc;           /* exact CPU time, in TSC ticks, until its last switch */
    uint64_t sys_tsc;           /* of that, time in system calls and page faults */
    struct cpu_times *times;    /* where its times go when it ends (time), or NULL */
    int nice;                   /* priority: -10 (first) to 10 (last); 0 normally */
    int policy;                 /* its scheduling class: SCHED_NORMAL, _IDLE or _DEADLINE */
    struct reservation reserve; /* for SCHED_DEADLINE */
    int64_t lent_rank;          /* the rank of the most urgent thread that waits for a
                                   mutex it holds, or RANK_NONE (mutex.c) */
    struct mutex *waits_for;    /* the mutex, */
    struct rwmutex *waits_for_rw;   /* or rwmutex, it waits for: guarded by mutex.c's lending lock */
    uint64_t loans;             /* times it was lent a rank */
    int passed_over;            /* times it was ready but another was picked (aging) */
    uint64_t ready_tsc;         /* since when it waits for the CPU, while it is ready */
    uint64_t switches;          /* times it got a CPU */
    uint64_t preempted;         /* times it lost one before it was done */
    uint64_t wait_tsc;          /* time it was ready and waited for a CPU */
    uint64_t worst_wait_tsc;    /* the longest of those waits */
    int cpu;                    /* its CPU: where it runs, or whose queue it is on (step 35) */
    uint64_t affinity;          /* the CPUs it may run on: bit n is CPU n          */
    struct thread *queue_next;  /* the next thread in that CPU's run queue (step 35) */
    bool wakeup_pending;        /* unblocked before it got to block (step 34) */
    bool kill_pending;          /* killed while running on another CPU (step 34) */
    int mutexes_held;           /* sleeping locks it holds now (step 36) */
    int in_syscall;             /* inside a system call: a kill waits for its end */
    bool waiting_for_mutex;     /* asleep in mutex_lock (step 36) */
    struct thread *wait_next;   /* the next waiter for the same mutex (step 36) */
    struct captured *print_into;  /* print_into_start: printing goes here */
    struct shell_stage *shell_stage;  /* the shell command it runs, in a pipeline */
    bool answers_person;        /* the shell: what it prints is not for the log (print.c) */
    struct log_limit log_limit; /* on the first: how much its program logged lately */
    bool rw_wants_write;        /* waiting for an rwmutex: alone, or shared */
    bool rw_granted;            /* set by the thread that handed it the rwmutex */
    uint64_t wake_tsc;          /* when a sleeping thread wakes up (TSC) */
    struct thread *sleep_next;  /* the next sleeper on its CPU (sorted by wake_tsc) */
    bool on_sleepers;           /* in its CPU's sleepers (a sleep, or a timed block) */
    uint64_t sleep_until;       /* nanosleep, when a signal came: until when (TSC), if it goes on */
    bool timed_out;             /* thread_block_timeout: the time ran out           */
    uint64_t address_space;     /* its CR3 value; 0 means the kernel's */
    uint64_t stack_canary;      /* its own stack canary (step 40) */
    uint64_t user_stack_top;    /* a program's random stack top (step 41) */
    uint64_t initial_rsp;       /* where its stack pointer starts: at argc */
    int pcid;                   /* its address space's TLB tag; 0: the kernel's (step 44) */
    uint64_t tlb_cpus;          /* CPUs whose TLBs may hold its entries (step 44) */
    uint64_t heap_base;         /* where its heap starts (random with ASLR)        */
    uint64_t brk;               /* the end of its heap (brk), from heap_base        */
    uint64_t heap_limit;        /* how big the heap may grow (RLIMIT_DATA)          */
    uint64_t fs_base, gs_base;  /* its program's FS and GS bases (step 45) */
    void (*entry)(void *);      /* the function the thread runs */
    void *arg;
    void *stack;                /* its stack, from kmalloc */
    struct open_file *files[MAX_FILES];   /* a user program's open files */
    uint8_t fd_flags[MAX_FILES];          /* FD_CLOEXEC, per descriptor  */
    char args[ARGS_MAX];        /* the text after the program's name */
    char cwd[PATH_MAX];         /* its working directory, for relative paths */
    /* Standard input and output, for a program the shell runs (step 28). */
    struct thread *prints_for;  /* print as this thread (the shell); NULL: screen */
    char *input;                /* what came down a pipe, from kmalloc, or NULL */
    void *start_frame;          /* fork, thread_spawn: its first registers, from kmalloc, until
                                   it runs; one killed before that never frees them itself */
    uint64_t input_length, input_offset;
    bool keyboard_input;        /* no pipe: read standard input from the keyboard */
    bool reading_keyboard;      /* inside a keyboard read now: let it end itself */
    bool keyboard_no_echo;      /* tcsetattr cleared ECHO: typed lines are not shown */
    int *exit_code;             /* where exit() puts its code, or NULL */
    char env[ENV_MAX];          /* exported variables: "NAME=value\n" lines */
    /* Waiting in the kernel for something that may never come (a pipe, a
       child): such a wait ends early when the thread is killed or sent a
       signal (thread_block_interruptible). */
    volatile bool interruptible;
    /* Signals (signal.c): which are waiting to be delivered, which are
       blocked, and what to do with each. Bit sig-1 stands for signal sig. */
    volatile uint32_t signals_pending;
    volatile uint32_t signal_mask;
    struct signal_action signal_actions[NSIG];
    int signal_depth;           /* handlers running now (nested), for sigreturn */
    uint32_t saved_mask;        /* sigsuspend: the mask to go back to after the handler */
    bool saved_mask_valid;
    uint64_t altstack_sp, altstack_size;   /* sigaltstack */
    bool altstack_disabled;
    volatile bool stopped;      /* on the first: SIGSTOP came, waiting for SIGCONT */
    bool halted;                /* its program is stopped, or a debugger stopped it: it waits */
    int kill_signal;            /* why kill_pending was set (SIGKILL, SIGINT ...) */
    uint64_t alarm_tick;        /* alarm(): when SIGALRM comes; 0 for never */
    int group;                  /* its process group (pgid): at first, the program */
                                /* the shell ran, for Ctrl+C: its */
                                /* id, shared by everything it spawned */
    /* A program started by another one (spawn): where its exit code and
       end are reported, for the parent's wait. And that parent's children. */
    struct child_status *status;
    struct child_status *children;  /* a list, the oldest first (process.c) */
    /* POSIX process facts: its parent, process group and session, ids,
       and limits. fork copies them; spawn and the shell start them fresh. */
    int parent_id;              /* 0: started by the kernel's shell */
    int sid;                    /* its session (setsid); the process group is `group` */
    uint32_t uid, euid, gid, egid;
    uint32_t umask;
    uint32_t denied;            /* DENY_ bits: what it gave up for good (SYS_DENY), */
    uint32_t denied_at_exec;    /* and what the next program it becomes or starts does */
    uint32_t caps_dropped;      /* CAP_ bits it can never have again (caps.h) */
    uint32_t caps_kept;         /* and those it has without being root */
    char app[PATH_MAX];         /* the folder of the app that its program is of (manifest.h), or "" */
    char program[PATH_MAX];     /* the path of its program's file */
    struct rlimit limits[RLIMIT_NLIMITS];
    struct thread *wait_queue_next;   /* in a wait_queue, while waiting */
    /* Demand paging (mmap.c): its mmap regions, where the next one goes,
       and how many pages it got by touching them. */
    struct vm_area *areas;
    uint64_t mmap_next;
    uint64_t page_faults;
    uint64_t image_pages;       /* pages of its program loaded on demand */
    uint64_t cow_copies;        /* pages it copied on write after fork */
    uint64_t cow_reused;        /* pages it wrote after fork that were its own by then */
    uint64_t huge_faults;       /* 2 MiB pages it got by touching memory */
    uint64_t resident_pages;    /* 4 KiB pages mapped in its address space now (ps) */
    bool out_of_memory;         /* its last page fault failed for lack of memory */
    /* Swap (mmap.c, swap.c). */
    uint64_t swapped_pages;     /* its pages in swap now                           */
    uint64_t swap_ins;          /* pages it read back from swap                    */
    bool no_swap;               /* mlock of its heap or stack: keep everything in  */
    int in_fault;               /* inside vm_fault: its page tables may change     */
    volatile int reclaim_busy;  /* another thread is taking its pages: wait        */
    /* Threads in programs (sys_thread.c). A program's first thread holds
       its process: the address space and memory map, the descriptors,
       the signal handlers, ids, children, limits and working directory.
       Its other threads point at it with `owner` and use its copies of
       all those (thread_process); each has only its own registers, kernel
       stack, TLS (fs_base), signal mask and pending signals. The first
       thread's record stays until every other one is freed. */
    struct thread *owner;       /* NULL: this is the process's first thread */
    int extra_threads;          /* on the first: its other threads not yet freed */
    struct mutex vm_mutex;      /* on the first: its memory map, page faults included */
    struct lock files_lock;     /* on the first: files[] and fd_flags[] */
    struct cpu_limit limit;     /* on the first: the most CPU time they may use (cpu_limit), */
    struct lock limit_lock;     /*   guarded by this, */
    uint64_t process_tsc;       /*   and what all its threads used so far (RLIMIT_CPU) */
    uint64_t cpu_warnings;      /*   SIGXCPUs it was sent: one for each second over */
    bool frozen;                /* the machine sleeps, and so does it (threads_freeze) */
    bool throttled;             /* it waits because its program used too much CPU time */
    bool threads_ending;        /* on the first: its threads are being ended: no new ones */
    bool group_exiting;         /* on the first: exit() in some thread ends them all */
    int group_exit_code;        /*   with this code                                 */
    uint64_t clear_tid;         /* a thread's user word: 0 and a futex wake when it ends */
    /* Open files a system call is using (get_file): each holds a reference
       until the call ends, so another thread's close cannot free it. */
    struct open_file *borrowed[4];
    int borrowed_count;
    /* Debugging (trace.h). */
    struct trace *trace;        /* on the first: set once a debugger has watched it */
    bool traces;                /* on the first: it is a debugger, and lets go when it ends, */
    bool traces_no_more;        /*   which it is doing now: it gets no other program */
    struct interrupt_frame *user_frame; /* its program's registers, at its last way into the kernel */
    bool trace_step;            /* stop after one more instruction */
    int trace_signal;           /* what the debugger lets it go on with */
    uint32_t trace_passed;      /* signals that the debugger has seen: they arrive now */
    bool frame_changed;         /* leave the kernel with all of user_frame's registers */
    struct thread *next;        /* all threads form a ring */
    struct thread *id_next;     /* the next in its bucket of the table by id */
};

/* The thread that holds t's process: t itself, or its program's first. */
static inline struct thread *thread_process(struct thread *t) {
    return t->owner ? t->owner : t;
}

/* Idle: find out whether the CPU has MONITOR/MWAIT (once, at boot), and
   switch between mwait and hlt (false if there is no mwait). */
void idle_init(void);
/* The machine sleeps (suspend.h): mwait, where it is used, takes the deepest state. */
void idle_deep(bool on);
bool idle_set_mwait(bool on);
bool idle_mwait(void);
bool idle_have_mwait(void);

/* Turn the code that is running now (kmain) into thread 0, "main",
   and give this CPU (the BSP) an idle thread. */
void threads_init(void);

/* On an AP: turn the code running now into this CPU's idle thread, and
   start taking threads to run. Never returns. */
__attribute__((noreturn)) void threads_run_ap(void);

/* The thread that is running now. */
struct thread *thread_current(void);

/* The process of the thread running now (thread_process). */
struct thread *process_current(void);

/* Threads in programs: a new thread in the running program's process,
   created paused (thread_resume starts it). NULL if there is no memory. */
struct thread *thread_create_member(void (*entry)(void *), void *arg);

/* End every other thread of process p (SIGKILL), without waiting. */
void thread_kill_members(struct thread *p);

/* Let other threads run for at least `ms` milliseconds. */
void thread_sleep(uint64_t ms);
/* thread_block, but for at most `ns` nanoseconds: false if the time ran
   out, true if thread_unblock (or a signal, when interruptible) came. */
bool thread_block_timeout(uint64_t ns);

/* Sleep at least `ns` nanoseconds, woken by this CPU's timer on time. */
void thread_sleep_ns(uint64_t ns);
/* From a CPU's timer interrupt: wake its sleepers that are due. */
void thread_wake_sleepers(uint64_t now);
/* Swap: the next user program after thread `after` (round robin) whose
   pages may be taken now, marked so that until thread_reclaim_end nothing
   else changes its page tables (they wait), and it is not freed.
   Never the caller's own. NULL if there is none. */
struct thread *thread_reclaim_next(int after);
void thread_reclaim_end(struct thread *t);
/* The owner's side: call after counting itself into in_syscall or
   in_fault; it waits while another thread takes its pages. */
void thread_reclaim_wait(struct thread *t);

/* Sleep (suspend.h). From threads_freeze(true) on every program stops on its way
   back to user mode, where it holds nothing; those that wait in the kernel stop
   when that is over. With false they all go on. */
void threads_freeze(bool freeze);
/* Does no program run any more, but for the caller? With `strict`, none waits for
   something that is about to come either, such as a disk. */
bool threads_frozen(bool strict);

/* Set t's alarm() time, in PIT ticks (0: none). */
void thread_set_alarm(struct thread *t, uint64_t tick);

/* Stop running until thread_unblock is called, after recording somewhere
   that this thread is waiting. If thread_unblock already came (from another
   CPU) since then, return at once. It can also return early, so call it in
   a loop that checks what you are waiting for. */
void thread_block(void);

/* Like thread_block, but it also ends when the thread is killed (or gets
   a signal). Returns false then: give up what you were waiting for. */
bool thread_block_interruptible(void);

/* SIGKILL and SIGSTOP cannot be blocked. */
#define SIG_BIT(sig) (1u << ((sig) - 1))
#define UNBLOCKABLE  (SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP))

/* Is a signal waiting for this thread that it does not block? */
static inline bool thread_signal_pending(const struct thread *t) {
    return (t->signals_pending & ~(t->signal_mask & ~UNBLOCKABLE)) != 0;
}

/* The signal that killed this thread, which has not ended yet; or 0. */
static inline int thread_killed_by(const struct thread *t) {
    return __atomic_load_n(&t->kill_pending, __ATOMIC_ACQUIRE) ? t->kill_signal : 0;
}

/* Send signal `sig` to program `id`: run its handler, or take the
   default action (end it, stop it, continue it, or nothing). False if
   there is no such program. */
bool thread_signal(int id, int sig);

/* Program `id`'s process group and session, or -1 if there is no such
   program. */
int thread_pgid_of(int id);
int thread_sid_of(int id);

/* Move program `id` into process group `pgid` (setpgid): 0, -ESRCH, or -EPERM.
   It must be of session `sid`, and not lead it, and the group its own or one
   that session has: whoever is in a group gets the signals of its terminal,
   and whoever leads a session says which group a terminal signals. */
int64_t thread_set_pgid(int id, int pgid, int sid);

/* Has session `sid` a process group `group`? And is that group orphaned: has
   none of its programs a parent in another group of the session, which could
   see it stop and let it go on? Then a terminal's signals do not stop it. */
bool thread_group_in_session(int group, int sid);
bool thread_group_orphaned(int group, int sid);

/* A program of `group`, in session `sid`, has lost its parent: if that leaves
   the group orphaned and one of it is stopped, all get SIGHUP and SIGCONT
   (POSIX), or it would stay for ever. */
void thread_group_lost_parent(int group, int sid);

/* SIGSTOP and friends: take the pending signal `sig`, and stop the running
   program, all its threads, until SIGCONT (or a kill). Does nothing if a
   SIGCONT took it back. */
void thread_stop_self(int sig);

/* The same for every program in a group (Ctrl+C). Returns how many got it. */
int thread_signal_group(int group, int sig);

/* For kill() from a program (item 71). May the calling process signal
   thread `id` (true if there is no such thread: the caller then says
   ESRCH)? And signal only the members of `group` that it may: how many
   were signalled (sig 0: only counted), and *denied if any were left out. */
bool thread_may_act_on(int id);
int thread_signal_group_checked(int group, int sig, bool *denied);

/* Should a wait end now, because the thread was killed or signalled? */
bool thread_interrupted(void);

/* Threads waiting for the same thing. The caller guards it with its own
   spinlock, held around add, remove and wake_all. */
struct wait_queue {
    struct thread *first;
};
void wait_queue_add(struct wait_queue *q, struct thread *t);
void wait_queue_remove(struct wait_queue *q, struct thread *t);
void wait_queue_wake_all(struct wait_queue *q);
/* Sleep on `q` until it is woken, letting go of `lock` (held now, and again on
   return) meanwhile. False if a signal or a kill ended it. */
bool wait_queue_sleep(struct wait_queue *q, struct lock *lock);

/* How urgent a thread is, as one number: the lowest goes first.
     RANK_RESERVED + its deadline   with a reservation that has budget left
     its nice value                 as an ordinary thread
     RANK_IDLE                      of the class SCHED_IDLE
   or what a waiter lent it, if that is lower (priority inheritance, mutex.c). */
#define RANK_RESERVED (-((int64_t)1 << 62))
#define RANK_IDLE     ((int64_t)1 << 40)
#define RANK_NONE     INT64_MAX
int64_t thread_rank(const struct thread *t);

/* Lend t the rank `rank`, until thread_return_rank: if that is more urgent
   than it is now, it runs as such at once. False if it was not. */
bool thread_lend_rank(struct thread *t, int64_t rank);
/* The running thread holds no mutex any more: give the loan back. */
void thread_return_rank(void);

/* Make a blocked thread ready to run again. Safe to call from interrupts. */
void thread_unblock(struct thread *t);

/* Free what is left of ended threads: their stacks, records and, for a
   program, its memory. The idle threads do this; anyone who waits for it must
   too, because a busy CPU has no idle time. Call it without locks. */
void thread_reap(void);

/* Start a new thread that runs entry(arg). Returns its id, or -1 if out of
   memory. (Not a pointer: on another CPU it may finish, and be freed,
   before we even look at it.) */
int thread_create(const char *name, void (*entry)(void *), void *arg);

/* The same, but the thread does not run until thread_resume: fill in its
   fields first. Returns NULL if out of memory. */
struct thread *thread_create_paused(const char *name, void (*entry)(void *), void *arg);

/* Let a paused thread run. */
void thread_resume(struct thread *t);

/* Throw away a paused thread instead (the idle thread frees it). */
void thread_discard(struct thread *t);

/* Give the CPU to the next ready thread. Returns when it is our turn again. */
void thread_yield(void);

/* End the running thread. Called automatically when its function returns. */
__attribute__((noreturn)) void thread_exit(void);

/* Called by the PIT on every tick (only on the BSP): wakes sleeping threads. */
void scheduler_tick(uint64_t now);

/* Called by each CPU's own local APIC timer: counts CPU time and decides
   when the running thread's time slice is used up. */
void scheduler_tick_cpu(void);

/* Called at the end of every hardware interrupt: switch threads if the
   time slice is used up. */
void thread_preempt(void);

/* Is the thread with this id still alive (not finished)? */
bool thread_exists(int id);

/* Stop the user program running in thread `id` (as Ctrl+C does).
   False if there is no such user thread. */
bool thread_kill(int id);

/* The same, saying which signal ended it: its exit code is 128 + sig,
   and a parent's waitpid sees WIFSIGNALED. */
bool thread_kill_signal(int id, int sig);

/* For getpriority and setpriority: a thread's nice value, or -1000. */
int thread_get_nice(int id);

/* How many threads have not finished yet. */
int threads_alive(void);

/* Print a line for every thread. */
void thread_list(void);

/* List every thread's stack canary, for the canary command (step 40). */
void thread_list_canaries(void);

/* For top: a copy of one thread's facts. run_tsc includes the time it
   has been running since its last switch. */
struct thread_info {
    int id;
    char name[16];
    enum thread_state state;
    int cpu;
    int nice;
    uint64_t run_tsc;
    int parent;                 /* the parent's id; 0 if the kernel started it */
    int group;                  /* a program's process group; 0 for kernel threads */
    bool program;               /* a user program (not a kernel thread) */
    int process;                /* the id of the program's first thread; its own id for those */
    uint32_t uid;               /* who it runs as */
    uint32_t caps, caps_limit;  /* CAP_ bits: what it has, and can ever have */
    uint32_t denied;            /* DENY_ bits: what it gave up */
    uint64_t pages;             /* 4 KiB pages in its address space now */
    int policy, limit;          /* its class, and its program's limit in percent */
    bool throttled;
    struct reservation reserve;
    uint64_t switches, preempted, loans, wait_tsc, worst_wait_tsc;     /* as in struct thread */
};

/* Fill `out` with up to `max` live threads (idle threads not included).
   Returns how many. */
int thread_snapshot(struct thread_info *out, int max);

/* CPU affinity: the CPUs a thread may run on, bit n for CPU n. Setting
   it moves the thread at once if it is waiting or running on a CPU it
   may no longer use. Returns 0, -ESRCH (no such thread) or -EINVAL (no
   online CPU in the mask). Get returns 0 for no such thread. */
int thread_set_affinity(int id, uint64_t mask);
uint64_t thread_get_affinity(int id);
uint64_t cpus_online_mask(void);

/* The thread balancer (called every 250 ms by balance.c): moves threads
   off CPUs they may not run on, and evens out busy CPUs. */
void thread_balance(void);
void thread_balance_set(bool on);
bool thread_balance_on(void);

/* Thread `id`'s parent `parent` has ended: it has no parent now (its
   getppid is 0, as for programs the shell starts). */
void thread_orphan(int id, int parent);

/* Time CPU `cpu` has spent idle, in TSC ticks, up to now. */
uint64_t cpu_idle_tsc(int cpu);

/* What the scheduler knows of one CPU (sched_stats.c shows it). Its threads are
   the ones that run on it, wait in its queue, or slept there last. */
struct cpu_sched_stats {
    int running;                /* 1, or 0 while the CPU is idle */
    int ready, sleeping, blocked;
    uint64_t switches, preempted, waits, wait_tsc, worst_wait_tsc;      /* as in struct cpu */
    uint32_t reserved;          /* percent of it that reservations have */
    uint64_t idle_tsc, total_tsc;       /* since the CPU started running threads */
};

/* Fill out[0] to out[cpu_count - 1]. */
void thread_cpu_stats(struct cpu_sched_stats *out);

/* The longest wait on `cpu` since the last call, in TSC ticks (balance.c
   asks once a second). */
uint64_t cpu_take_recent_wait(int cpu);

/* Thread `id`'s scheduling class, nice value and reservation. Set returns 0,
   -ESRCH, -EINVAL (no such class, or senseless times) or -EBUSY (no CPU that
   it may use has that much left to promise). A thread with a reservation stays
   on the CPU that keeps it. */
int thread_set_sched(int id, const struct sched_attr *a);
int thread_get_sched(int id, struct sched_attr *out);

/* A new thread takes its creator's class; a reservation stays with the one
   that has it. */
void thread_inherit_sched(struct thread *child, const struct thread *parent);

/* Limit program `id` to `percent` of a CPU (0: no limit, -1: only ask).
   Returns what it was, -ESRCH, or -EPERM if that lifts a limit and may_raise
   is false. */
int thread_cpu_limit(int id, int percent, bool may_raise);

/* ---- For debuggers (trace.c) ---- */

/* Call `look` with thread `id`, which stays as it is meanwhile: the list of all
   threads is locked. -ESRCH if there is none; else what `look` returns. */
int64_t thread_with(int id, int64_t (*look)(struct thread *t, void *arg), void *arg);

/* These are for such a function. The threads of program p, itself first: after
   `t` (NULL: from the start), or NULL at the end. */
struct thread *thread_next_member(struct thread *p, struct thread *t);
/* Those of p that need not halt any more go on. */
void thread_members_go(struct thread *p);
/* Those of p that run on a CPU enter the kernel now, and see that they halt. */
void thread_members_poke(struct thread *p);
/* Will t not touch its registers or its memory until it goes on, or what it
   waits for in the kernel comes? */
bool thread_is_still(const struct thread *t);

/* Program `id`'s memory map for the caller alone, as for swap: nothing else uses
   or frees it until thread_reclaim_end. NULL if it is in use right now, or
   there is no such program; *gone says which. The program must be one that a
   debugger watches (vm_enter then takes the lock). */
struct thread *thread_take_memory(int id, bool *gone);

/* Wait while the running thread has to halt. */
void thread_halt(void);

/* The running thread is about to go back to its program, holding nothing: if
   the program used more CPU time than cpu_limit allows, wait here; past
   RLIMIT_CPU, it gets its signal. */
void thread_check_limits(void);

/* Set thread `id`'s nice value (-10 to 10). False if there is no such thread. */
bool thread_set_nice(int id, int nice);

/* Copy the name of the thread running on `cpu` into `name` (16 bytes). */
void thread_running_on(int cpu, char *name);
