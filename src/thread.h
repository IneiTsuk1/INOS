#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "path.h"

#define MAX_FILES 8              /* open files per thread         */
#define ARGS_MAX  64             /* bytes of arguments, with '\0'  */
#define ENV_MAX   512            /* bytes of exported variables    */

struct open_file;                /* defined in syscall.c          */

enum thread_state {
    THREAD_READY,       /* waiting for its turn on the CPU */
    THREAD_RUNNING,     /* on the CPU right now            */
    THREAD_SLEEPING,    /* waiting for a time to pass      */
    THREAD_BLOCKED,     /* waiting for an event, such as a key press */
    THREAD_DEAD,        /* finished, waiting to be cleaned up */
    THREAD_NEW,         /* created, but not allowed to run yet (step 34) */
};

/* Signal numbers, as on Linux. */
#define SIGINT   2                  /* Ctrl+C */
#define SIGKILL  9                  /* cannot be caught */
#define SIGUSR1 10
#define SIGUSR2 12
#define SIGTERM 15
#define SIG_DFL  0                  /* a handler of 0: the default, which ends it */
#define SIG_IGN  1                  /* 1: ignore the signal */

struct thread {
    uint64_t rsp;               /* saved stack pointer while not running */
    int id;
    char name[16];
    enum thread_state state;
    uint64_t cpu_ticks;         /* timer ticks spent running */
    uint64_t run_tsc;           /* exact CPU time, in TSC ticks, until its last switch */
    int nice;                   /* priority: -10 (first) to 10 (last); 0 normally */
    int passed_over;            /* times it was ready but another was picked (aging) */
    int cpu;                    /* its CPU: where it runs, or whose queue it is on (step 35) */
    struct thread *queue_next;  /* the next thread in that CPU's run queue (step 35) */
    bool wakeup_pending;        /* unblocked before it got to block (step 34) */
    bool kill_pending;          /* killed while running on another CPU (step 34) */
    int mutexes_held;           /* sleeping locks it holds now (step 36) */
    bool waiting_for_mutex;     /* asleep in mutex_lock (step 36) */
    struct thread *wait_next;   /* the next waiter for the same mutex (step 36) */
    uint64_t wake_tick;         /* when a sleeping thread wakes up */
    uint64_t address_space;     /* its CR3 value; 0 means the kernel's */
    uint64_t stack_canary;      /* its own stack canary (step 40) */
    uint64_t user_stack_top;    /* a program's random stack top (step 41) */
    int pcid;                   /* its address space's TLB tag; 0: the kernel's (step 44) */
    uint64_t tlb_cpus;          /* CPUs whose TLBs may hold its entries (step 44) */
    uint64_t heap_pages;        /* pages of memory() it has now (step 44) */
    uint64_t fs_base, gs_base;  /* its program's FS and GS bases (step 45) */
    void (*entry)(void *);      /* the function the thread runs */
    void *arg;
    void *stack;                /* its stack, from kmalloc */
    struct open_file *files[MAX_FILES];   /* a user program's open files */
    char args[ARGS_MAX];        /* the text after the program's name */
    char cwd[PATH_MAX];         /* its working directory, for relative paths */
    /* Standard input and output, for a program the shell runs (step 28). */
    struct thread *prints_for;  /* print as this thread (the shell); NULL: screen */
    char *input;                /* what came down a pipe, from kmalloc, or NULL */
    uint64_t input_length, input_offset;
    bool keyboard_input;        /* no pipe: read standard input from the keyboard */
    bool reading_keyboard;      /* inside a keyboard read now: let it end itself */
    int *exit_code;             /* where exit() puts its code, or NULL */
    char env[ENV_MAX];          /* exported variables: "NAME=value\n" lines */
    /* Waiting in the kernel for something that may never come (a pipe, a
       child): such a wait ends early when the thread is killed or sent a
       signal (thread_block_interruptible). */
    volatile bool interruptible;
    /* Signals (signal.c): which are waiting to be delivered, and where
       the program's handlers are (0: the default action). */
    volatile uint32_t signals_pending;
    uint64_t signal_handlers[32];
    uint64_t signal_trampoline; /* the library's code that calls sigreturn */
    bool in_signal_handler;     /* running a handler: hold further signals */
    int group;                  /* the program the shell ran, for Ctrl+C: its */
                                /* id, shared by everything it spawned */
    /* A program started by another one (spawn): where its exit code and
       end are reported, for the parent's wait. And that parent's children. */
    struct child_status *status;
    struct child_status *children[16];
    struct thread *wait_queue_next;   /* in a wait_queue, while waiting */
    /* Demand paging (mmap.c): its mmap regions, where the next one goes,
       and how many pages it got by touching them. */
    struct vm_area *areas;
    uint64_t mmap_next;
    uint64_t page_faults;
    uint64_t image_pages;       /* pages of its program loaded on demand */
    struct thread *next;        /* all threads form a ring */
};

/* Turn the code that is running now (kmain) into thread 0, "main",
   and give this CPU (the BSP) an idle thread. */
void threads_init(void);

/* On an AP: turn the code running now into this CPU's idle thread, and
   start taking threads to run. Never returns. */
__attribute__((noreturn)) void threads_run_ap(void);

/* The thread that is running now. */
struct thread *thread_current(void);

/* Let other threads run for at least `ms` milliseconds. */
void thread_sleep(uint64_t ms);

/* Stop running until thread_unblock is called, after recording somewhere
   that this thread is waiting. If thread_unblock already came (from another
   CPU) since then, return at once. It can also return early, so call it in
   a loop that checks what you are waiting for. */
void thread_block(void);

/* Like thread_block, but it also ends when the thread is killed (or gets
   a signal). Returns false then: give up what you were waiting for. */
bool thread_block_interruptible(void);

/* Is a signal waiting for this thread? */
static inline bool thread_signal_pending(const struct thread *t) {
    return t->signals_pending != 0 && !t->in_signal_handler;
}

/* Send signal `sig` to program `id`: run its handler, or end it (the
   default, and always for SIGKILL). False if there is no such program. */
bool thread_signal(int id, int sig);

/* The same for every program in a group (Ctrl+C). Returns how many got it. */
int thread_signal_group(int group, int sig);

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

/* Make a blocked thread ready to run again. Safe to call from interrupts. */
void thread_unblock(struct thread *t);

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
};

/* Fill `out` with up to `max` live threads (idle threads not included).
   Returns how many. */
int thread_snapshot(struct thread_info *out, int max);

/* Time CPU `cpu` has spent idle, in TSC ticks, up to now. */
uint64_t cpu_idle_tsc(int cpu);

/* Set thread `id`'s nice value (-10 to 10). False if there is no such thread. */
bool thread_set_nice(int id, int nice);

/* Copy the name of the thread running on `cpu` into `name` (16 bytes). */
void thread_running_on(int cpu, char *name);
