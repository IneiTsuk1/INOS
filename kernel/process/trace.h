#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "inos/abi.h"
#include "thread.h"

struct interrupt_frame;

/* Debugging: one program, the debugger, watches another one (SYS_PTRACE;
   docs/debugger.md). When something happens to the other that a debugger wants
   to know, all its threads stand still on their way back to user mode, and the
   debugger's waitpid tells it. Then it may look at registers and memory, change
   them, and let the program go on.

   The breakpoints are the kernel's: it puts the int3 instructions in the
   program's own copy of its code, hides them from the debugger, leaves them out
   of a child that the program forks, and takes them all away when the debugger
   lets go, or ends. So a debugger that crashes does not take a running program
   with it.

   The threads' part is in thread_halt.c (thread_halt and its neighbours), the
   memory's in mmap.c (vm_look), the parent's in process.c. */

struct trace_break {
    uint64_t address;
    uint8_t byte;                   /* what the int3 is in the place of */
};

/* On a program's first thread, from when it is first watched until it is freed.
   The first part is guarded by the lock on all threads (thread_with), the
   breakpoints by the program's memory map. */
struct trace {
    int debugger;                   /* its id; 0: nobody watches the program now */
    bool started;                   /* the debugger started it (TRACEME): it ends with it */
    volatile bool stopped;
    volatile int only;              /* stopped, but for this thread, which makes one step */
    struct ptrace_event event;      /* why it stopped */
    struct trace_break breaks[PTRACE_BREAKS_MAX];
    int break_count;
    uint64_t lifted;                /* a breakpoint that is out for a step, or 0 */
};

/* Is program p watched now? */
static inline bool trace_active(const struct thread *p) {
    return p->trace != NULL && __atomic_load_n(&p->trace->debugger, __ATOMIC_SEQ_CST) != 0;
}

/* Does another program look into p's memory? Once it did, p always locks its
   memory map, like a program with threads. */
static inline bool trace_shares_memory(const struct thread *p) {
    return __atomic_load_n(&p->trace, __ATOMIC_SEQ_CST) != NULL;
}

/* Has a debugger stopped t's program, and t with it? */
static inline bool trace_halts(const struct thread *t) {
    const struct trace *tr = thread_process((struct thread *)t)->trace;
    return tr && tr->stopped && tr->only != t->id;
}

/* What trace_report says, but for a signal. */
#define TRACE_NOT_WATCHED (-1)
#define TRACE_AGAIN       (-2)      /* another thread's event stopped the program first, and it
                                       went on meanwhile: look again at what happened */

/* The running thread, on its way back to its program and holding nothing: tell
   the debugger, stop the program, and wait until it goes on. Then the signal that
   it goes on with (0: none), or one of the above. */
int trace_report(int kind, int signal, uint64_t address);

/* The same for a signal that is there anyway: the one that comes of it is sent
   to the running thread, and reported no more. */
void trace_signal_self(int signal);

/* A fault of the program's own, about `address`: true if the debugger lets it go
   on without the signal, and the instruction runs again. */
bool trace_fault(int signal, uint64_t address);

/* An int3 of the program's: was it a breakpoint? Then it has been reported, and
   the program goes on with the instruction there. */
bool trace_breakpoint(struct interrupt_frame *frame);

/* A debug exception in the program: the end of a step, if it makes one. False
   if nobody watches it. */
bool trace_stepped(struct interrupt_frame *frame);

/* The running thread makes no step any more: something else came first. */
void trace_step_ends(struct thread *me);

/* The last thing before user mode. `call_made`: it was to make one step, and
   that was the system call which ends now. */
void trace_leave(struct interrupt_frame *frame, bool call_made);

/* execve, with the old program gone: its breakpoints went too. And the new one
   is about to start with `frame`. */
void trace_exec(struct thread *p);
void trace_exec_done(struct interrupt_frame *frame);

/* fork: take the breakpoints out of the child's memory. False without memory. */
bool trace_fork(struct thread *p, struct thread *child);

/* The running thread ends. */
void trace_thread_ends(struct thread *me);
/* And it is a debugger: it lets go of every program that it watches, and ends
   those that it started (sys_trace.c). */
void trace_debugger_ends(struct thread *me);
