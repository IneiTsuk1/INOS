#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "gdt.h"
#include "lock.h"

struct thread;

/* A CPU's own list of threads that are ready to run (step 35). */
struct run_queue {
    struct lock lock;           /* guards the list, and the state of every thread whose cpu is this one */
    struct thread *head, *tail; /* run from the head, add at the tail */
    int length;
    /* Threads asleep on this CPU, soonest first (thread_sleep_ns), and
       when the first one is due (TSC; 0: nobody sleeps here). */
    struct thread *sleepers;
    volatile uint64_t next_wake_tsc;
};

#define MAX_CPUS       16

/* Everything the kernel keeps for one CPU. */
struct cpu {
    struct cpu *self;           /* points to itself: gs:0 reads it (step 32)   */
    uint64_t stack_top;         /* an AP's first kernel stack; smp.asm reads it */
    uint64_t stack_canary;      /* the running thread's canary: gs:16 (step 40) */
    int in_nmi;                 /* inside the NMI handler? nmi.asm, gs:24 (step 45) */
    int index;                  /* 0 is the CPU that booted, the BSP           */
    /* For the syscall instruction, which does not switch stacks itself
       (syscall_entry.asm). */
    uint64_t syscall_stack;     /* gs:32: the running thread's kernel stack top */
    uint64_t syscall_user_rsp;  /* gs:40: the program's stack pointer, for a moment */
    uint64_t syscall_iretq;     /* gs:48: go back with iretq, every register as */
                                /* the frame says (sigreturn) */
    uint32_t lapic_id;          /* its local APIC's ID: how hardware names it  */
    volatile bool online;       /* has it started running our code?           */
    uint64_t interrupts;        /* interrupts handled on this CPU (step 32)    */
    uint64_t timer_ticks;       /* its local APIC timer's ticks (step 33)      */
    uint32_t timer_speedup;     /* its timer runs this many times 100 Hz (prof) */
    uint32_t timer_subtick;     /* interrupts since the last 100 Hz tick       */
    bool timer_stopped;         /* tickless idle: its timer is off until it has work */
    uint64_t timer_interrupts;  /* every local APIC timer interrupt, at any speed */
    uint64_t tickless_sleeps;   /* times its idle thread stopped the timer     */
    uint64_t next_tick_tsc;     /* when its next time-slice tick is due (TSC)  */
    uint64_t sleep_wakes;       /* timer interrupts that woke a sleeper on time */
    uint64_t ipis;              /* IPIs it has received (step 33)              */
    /* The scheduler's per-CPU part (step 34). Only this CPU changes them;
       current changes in schedule(), under this CPU's queue lock (step 35). */
    struct thread *current;     /* the thread running on this CPU              */
    struct thread *idle;        /* runs when there is nothing else to run      */
    int64_t current_rank;       /* how urgent current is (sched_rank): a more urgent
                                   thread that becomes ready takes the CPU at once.
                                   Guarded by the queue's lock */
    uint64_t charge_tsc;        /* until when current's CPU time was counted against
                                   its reservation and its program's limits */
    uint64_t sched_event_tsc;   /* when a reservation's budget ends or comes back, so
                                   schedule() must look again (0: never) */
    uint32_t reserved;          /* what reservations have of it (reserve.h): atomics */
    int slice_left;             /* ticks left in current's time slice          */
    volatile bool need_switch;  /* switch threads at the end of this interrupt */
    uint64_t idle_ticks;        /* ticks spent in the idle thread              */
    /* Exact time, from the TSC: kept up to date at every thread switch. */
    uint64_t start_tsc;         /* when it started running threads             */
    uint64_t switch_tsc;        /* when its current thread got the CPU         */
    uint64_t idle_tsc;          /* time its idle thread has had, until switch_tsc */
    struct run_queue queue;     /* its ready threads (step 35)                 */
    uint64_t steals;            /* threads it took from busier CPUs (step 35)  */
    uint64_t moved_in;          /* threads the balancer or affinity moved here */
    /* Statistics (sched_stats.c), changed in schedule() under the queue's lock. A
       wait is the time from when a thread is ready until it gets the CPU. */
    uint64_t switches;          /* times it went from one thread to another    */
    uint64_t preempted;         /* of those, times the old one could have gone on */
    uint64_t waits;             /* threads that got this CPU after a wait      */
    uint64_t wait_tsc;          /* how long all of them waited                 */
    uint64_t worst_wait_tsc;    /* the longest wait since the start            */
    uint64_t recent_wait_tsc;   /* the longest since cpu_take_recent_wait      */
    /* A thread that may not run here any more (its affinity changed while
       it ran): schedule() parks it here, and once its registers are saved
       the next thread puts it on a CPU it may use (finish_move). */
    struct thread *moving;
    /* A function another CPU asked this one to run (step 38). */
    void (*call_fn)(void *);
    void *call_arg;
    volatile bool call_pending;
    uint64_t calls;             /* how many such calls it has run              */
    uint64_t gdt[7];            /* its own GDT ...                             */
    struct tss tss;             /* ... and TSS                                  */
    /* The stacks for the four exceptions that cannot trust the one in use.
       These have no guard pages: they serve until gdt_guard_stacks has made
       better ones (kstack.h), or if there is no memory for those. */
    uint8_t fault_stack[8192] __attribute__((aligned(16)));   /* for double faults (8 KiB from step 40) */
    uint8_t nmi_stack[4096] __attribute__((aligned(16)));     /* for NMIs: IST 2 (step 45) */
    uint8_t debug_stack[4096] __attribute__((aligned(16)));   /* debug exceptions: IST 3 */
    uint8_t mce_stack[4096] __attribute__((aligned(16)));     /* machine checks: IST 4   */
    uint64_t guarded_ist[4];    /* the tops of the better ones, IST 1 to 4; 0: none */
    uint64_t nmis;              /* NMIs it has received (step 45)              */
    /* The lockup watchdog (nmi.c): when its timer last got through, and
       how often it was found with interrupts off for too long. */
    volatile uint64_t heartbeat_tsc;
    uint64_t lockups;
    /* Idle (idle.c): time its idle thread spent halted (hlt or mwait,
       the C1 state), and how many times it halted. */
    uint64_t halted_tsc;
    volatile uint64_t halt_start;   /* when the halt going on now began, or 0 */
    uint64_t halts;
    volatile uint64_t idle_wake;    /* mwait watches this line          */
};

extern struct cpu cpus[MAX_CPUS];
extern int cpu_count;           /* how many entries of cpus[] are in use */

/* Fill in cpus[0] for the CPU that is running now: call first in kmain. */
void cpu_init_bsp(void);

/* Point this CPU's GS base at `cpu`, so cpu_current() can find it. */
void cpu_set_gs(struct cpu *cpu);

/* The CPU this code is running on: one memory read through GS. Only
   valid in the kernel, where GS holds the kernel's value (see swapgs in
   interrupts.asm). */
static inline struct cpu *cpu_current(void) {
    struct cpu *cpu;
    __asm__ volatile ("mov %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

/* The ID of the local APIC of the CPU this code is running on, from CPUID:
   it says which CPU this is without GS. */
uint32_t cpu_apic_id(void);

/* Start the other CPUs (the APs) with Limine's help. Needs the heap. */
void smp_init(void);

/* Print a line for each CPU. */
void cpu_list(void);
