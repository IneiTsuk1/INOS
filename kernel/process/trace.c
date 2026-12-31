/* Watching a program for a debugger: see trace.h, and ptrace in sys_trace.c. */
#include "trace.h"
#include "cpu.h"
#include "idt.h"
#include "mmap.h"
#include "process.h"
#include "inos/errno.h"

#define FLAG_TF 0x100ull                /* RFLAGS: a debug exception after the next instruction */

/* ---- A program stops ------------------------------------------------------ */

/* With all threads locked: t's program stops for `arg`, a struct ptrace_event.
   False if nobody watches it. -EAGAIN: it has stopped already. */
static int64_t begin_stop(struct thread *t, void *arg) {
    struct thread *p = thread_process(t);
    if (!trace_active(p)) return 0;
    struct trace *tr = p->trace;
    if (tr->stopped && tr->only != t->id) return -EAGAIN;
    tr->event = *(struct ptrace_event *)arg;
    tr->only = 0;
    __atomic_store_n(&tr->stopped, true, __ATOMIC_SEQ_CST);
    t->trace_signal = 0;
    thread_members_poke(p);
    return 1;
}

/* What trace_report says, but for a signal. */
#define TRACE_NOT_WATCHED (-1)
#define TRACE_AGAIN       (-2)      /* another thread's event stopped the program first, and it
                                       went on meanwhile: look again at what happened */

/* The running thread, on its way back to its program and holding nothing: tell
   the debugger, stop the program, and wait until it goes on. Then the signal that
   it goes on with (0: none), TRACE_NOT_WATCHED or TRACE_AGAIN. */
static int trace_report(int kind, int signal, uint64_t address) {
    struct thread *me = thread_current(), *p = thread_process(me);
    if (!trace_active(p)) return TRACE_NOT_WATCHED;
    if (me->kill_pending) return 0;
    struct ptrace_event e = { sizeof(e), kind, me->id, signal, address };
    int64_t first = thread_with(me->id, begin_stop, &e);
    if (first == 0 || first == -ESRCH) return TRACE_NOT_WATCHED;
    trace_step_ends(me);
    if (first == 1) process_traced(p, signal);
    thread_halt();
    if (first != 1) return TRACE_AGAIN;
    int sent = me->trace_signal;
    me->trace_signal = 0;
    return sent;
}

/* The debugger lets the running thread go on with `signal`. */
static void take_signal(int signal) {
    if (signal <= 0) return;
    struct thread *me = thread_current();
    me->trace_passed |= SIG_BIT(signal);
    __atomic_or_fetch(&me->signals_pending, SIG_BIT(signal), __ATOMIC_SEQ_CST);
}

void trace_signal_self(int signal) {
    int sent = trace_report(PTRACE_EVENT_SIGNAL, signal, 0);
    if (sent >= 0) take_signal(sent);
    else __atomic_or_fetch(&thread_current()->signals_pending, SIG_BIT(signal), __ATOMIC_SEQ_CST);
}

bool trace_fault(int signal, uint64_t address) {
    int sent = trace_report(PTRACE_EVENT_SIGNAL, signal, address);
    if (sent == TRACE_NOT_WATCHED) return false;
    if (sent > 0 && sent == signal) {
        thread_current()->trace_passed |= SIG_BIT(signal);
        return false;
    }
    take_signal(sent);
    return true;
}

/* ---- Breakpoints and steps ------------------------------------------------- */

static struct trace_break *break_at(struct trace *tr, uint64_t address) {
    for (int i = 0; i < tr->break_count; i++) if (tr->breaks[i].address == address) return &tr->breaks[i];
    return NULL;
}

bool trace_breakpoint(struct interrupt_frame *frame) {
    struct thread *p = process_current();
    if (!trace_active(p)) return false;
    uint64_t address = frame->rip - 1;
    /* The debugger takes no breakpoint away before we stand still, which is
       after this. */
    bool locked = vm_enter(p);
    bool ours = break_at(p->trace, address) != NULL;
    vm_leave(p, locked);
    if (!ours) return false;
    frame->rip = address;
    take_signal(trace_report(PTRACE_EVENT_BREAK, SIGTRAP, address));
    return true;
}

bool trace_stepped(struct interrupt_frame *frame) {
    struct thread *me = thread_current();
    if (!trace_active(thread_process(me))) return false;
    frame->rflags &= ~FLAG_TF;
    if (me->trace_step) take_signal(trace_report(PTRACE_EVENT_STEP, SIGTRAP, 0));
    return true;
}

void trace_step_ends(struct thread *me) {
    if (!me->trace_step) return;
    me->trace_step = false;
    if (me->user_frame) me->user_frame->rflags &= ~FLAG_TF;
}

void trace_leave(struct interrupt_frame *frame, bool call_made) {
    struct thread *me = thread_current();
    if (thread_process(me)->trace == NULL) return;
    if (call_made && me->trace_step) take_signal(trace_report(PTRACE_EVENT_STEP, SIGTRAP, 0));
    if (me->trace_step) {
        frame->rflags |= FLAG_TF;
        me->frame_changed = true;       /* sysret would step once too early */
    }
    if (me->frame_changed) {
        me->frame_changed = false;
        if (frame->vector == 0x80) cpu_current()->syscall_iretq = 1;
    }
}

/* ---- A new program, a child, the end --------------------------------------- */

void trace_exec(struct thread *p) {
    if (p->trace == NULL) return;
    p->trace->break_count = 0;
    p->trace->lifted = 0;
}

void trace_exec_done(struct interrupt_frame *frame) {
    struct thread *me = thread_current();
    me->user_frame = frame;
    trace_step_ends(me);
    take_signal(trace_report(PTRACE_EVENT_EXEC, SIGTRAP, 0));
}

bool trace_fork(struct thread *p, struct thread *child) {
    struct trace *tr = p->trace;
    if (tr == NULL) return true;
    for (int i = 0; i < tr->break_count; i++) {
        struct trace_break *b = &tr->breaks[i];
        if (b->address != tr->lifted && vm_look(child, b->address, &b->byte, 1, true) != 1) return false;
    }
    return true;
}

/* The one thread that was to run ended, or waits for the others: then its step
   is over. */
static int64_t step_is_lost(struct thread *t, void *arg) {
    struct thread *p = thread_process(t);
    if (!trace_active(p) || !p->trace->stopped || p->trace->only != t->id) return 0;
    *(struct ptrace_event *)arg = (struct ptrace_event){ sizeof(struct ptrace_event), PTRACE_EVENT_STOP,
                                                         p->id, SIGSTOP, 0 };
    p->trace->event = *(struct ptrace_event *)arg;
    p->trace->only = 0;
    return 1;
}

void trace_thread_ends(struct thread *me) {
    if (me->owner) {
        struct ptrace_event e;
        if (thread_with(me->id, step_is_lost, &e) == 1) process_traced(me->owner, e.signal);
    } else if (me->address_space) {
        trace_debugger_ends(me);
    }
}
