#include "signal.h"
#include "fpu.h"
#include "cpu.h"
#include "idt.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "trace.h"
#include "usercopy.h"
#include "user.h"
#include "inos/abi.h"
#include "inos/errno.h"

/* What the kernel leaves on the program's stack for a handler: the
   address the handler returns to (the library's restorer, which calls
   sigreturn), the signal mask to put back, and the interrupted context. */
struct signal_frame {
    uint64_t return_address;
    uint64_t saved_mask;
    struct interrupt_frame saved;
    uint64_t fpu_saved;                         /* item 66: `fpu` holds the interrupted state */
    uint8_t fpu[FPU_AREA] __attribute__((aligned(FPU_ALIGN)));
};

/* Flags a program may set for itself: carry, parity, adjust, zero, sign,
   direction, overflow and alignment check. Not the trap flag, IOPL or NT;
   and interrupts stay on. */
#define USER_FLAGS  0x40CD5ull
#define FLAG_IF     0x200ull
#define FLAG_DF     0x400ull
#define FLAG_TF     0x100ull

/* What a signal does with no handler: see thread_signal.c's twin. */
static bool default_ignores(int sig) {
    return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT;
}

static bool default_stops(int sig) {
    return sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
}

int64_t signal_action(int sig, const struct inos_sigaction *act, struct inos_sigaction *old) {
    struct thread *t = thread_current();
    if (sig <= 0 || sig >= NSIG) return -EINVAL;
    struct signal_action *a = &thread_process(t)->signal_actions[sig];
    if (old) {
        old->handler = a->handler;
        old->mask = a->mask;
        old->flags = a->flags;
        old->restorer = a->restorer;
    }
    if (act == NULL) return 0;
    if (sig == SIGKILL || sig == SIGSTOP) return -EINVAL;   /* cannot be caught or ignored */
    if (act->handler > SIG_IGN &&
        (act->handler >= USER_SPACE_END || act->restorer == 0 || act->restorer >= USER_SPACE_END)) {
        return -EFAULT;
    }
    a->handler = act->handler;
    a->mask = act->mask & ~(uint64_t)UNBLOCKABLE;
    a->flags = act->flags;
    a->restorer = act->restorer;
    /* POSIX: setting SIG_IGN (or a default that ignores) drops it if pending. */
    if (act->handler == SIG_IGN || (act->handler == SIG_DFL && default_ignores(sig))) {
        __atomic_and_fetch(&t->signals_pending, ~SIG_BIT(sig), __ATOMIC_SEQ_CST);
    }
    return 0;
}

int64_t signal_procmask(int how, const uint64_t *set, uint64_t *old) {
    struct thread *t = thread_current();
    if (old) *old = t->signal_mask;
    if (set == NULL) return 0;
    uint32_t mask = t->signal_mask;
    switch (how) {
    case SIG_BLOCK:   mask |= (uint32_t)*set; break;
    case SIG_UNBLOCK: mask &= ~(uint32_t)*set; break;
    case SIG_SETMASK: mask = (uint32_t)*set; break;
    default: return -EINVAL;
    }
    t->signal_mask = mask & ~UNBLOCKABLE;
    return 0;
}

int64_t signal_kill(int64_t id, uint64_t sig) {
    if (sig >= NSIG) return -EINVAL;
    struct thread *me = process_current();
    if (id < -0x7FFFFFFF) return -ESRCH;        /* no group has such a number */
    if (id == 0 || id < -1) {                   /* a process group: ours, or -id */
        int group = id == 0 ? me->group : (int)-id;
        if (sig == 0 && group == me->group) return 0;
        /* Only the members this user may signal (item 71); EPERM if
           there were some, but none of them. */
        bool denied;
        int sent = thread_signal_group_checked(group, (int)sig, &denied);
        return sent > 0 ? 0 : denied ? -EPERM : -ESRCH;
    }
    if (id == -1) return -EPERM;                /* "every process": not for programs */
    if (id > 0x7FFFFFFF) return -ESRCH;
    if (!thread_exists((int)id)) return -ESRCH;
    if (!thread_may_act_on((int)id)) return -EPERM;     /* another user's (item 71) */
    if (sig == 0) return 0;                     /* it is there, and may be signalled */
    return thread_signal((int)id, (int)sig) ? 0 : -ESRCH;
}

int64_t signal_altstack(const struct inos_stack *ss, struct inos_stack *old, uint64_t user_rsp) {
    struct thread *t = thread_current();
    bool on = t->altstack_size && !t->altstack_disabled && user_rsp >= t->altstack_sp &&
              user_rsp < t->altstack_sp + t->altstack_size;
    if (old) {
        old->ss_sp = t->altstack_sp;
        old->ss_size = t->altstack_size;
        old->ss_flags = on ? SS_ONSTACK : (t->altstack_size == 0 || t->altstack_disabled) ? SS_DISABLE : 0;
        old->unused = 0;
    }
    if (ss == NULL) return 0;
    if (on) return -EPERM;                      /* not while running on it */
    if (ss->ss_flags & SS_DISABLE) {
        t->altstack_disabled = true;
        return 0;
    }
    if (ss->ss_flags != 0) return -EINVAL;
    if (ss->ss_size < MINSIGSTKSZ) return -ENOMEM;
    if (ss->ss_sp >= USER_SPACE_END || ss->ss_size > USER_SPACE_END - ss->ss_sp) return -EFAULT;
    t->altstack_sp = ss->ss_sp;
    t->altstack_size = ss->ss_size;
    t->altstack_disabled = false;
    return 0;
}

/* Make `frame` enter the handler for `sig`. False if the stack is bad. */
static bool enter_handler(struct thread *t, struct interrupt_frame *frame, int sig) {
    struct signal_action *a = &thread_process(t)->signal_actions[sig];
    uint64_t saved_mask = t->signal_mask;
    if (t->saved_mask_valid) {                  /* sigsuspend: give back the mask from before */
        saved_mask = t->saved_mask;
        t->saved_mask_valid = false;
    }
    /* All of it goes to the program: clear the padding too, and the bytes
       of the FPU area that the CPU does not write. */
    struct signal_frame sf;
    memset(&sf, 0, sizeof(sf));
    sf.return_address = a->restorer;
    sf.saved_mask = saved_mask;
    sf.saved = *frame;
    sf.fpu_saved = fpu_signal_save(sf.fpu);
    uint64_t top = frame->rsp - 128;            /* below the red zone */
    bool on_alt = t->altstack_size && frame->rsp >= t->altstack_sp &&
                  frame->rsp < t->altstack_sp + t->altstack_size;
    if ((a->flags & SA_ONSTACK) && t->altstack_size && !t->altstack_disabled && !on_alt) {
        top = t->altstack_sp + t->altstack_size;
    }
    /* Aligned as at a call: RSP + 8 a multiple of 16. */
    uint64_t sp = ((top - sizeof(sf)) & ~15ull) - 8;
    if (!copy_to_user(sp, &sf, sizeof(sf))) return false;
    frame->rip = a->handler;
    frame->rdi = (uint64_t)sig;
    frame->rsp = sp;
    frame->rflags &= ~(FLAG_DF | FLAG_TF);      /* as the ABI expects at a call */
    t->signal_mask |= (uint32_t)a->mask;
    if (!(a->flags & SA_NODEFER)) t->signal_mask |= SIG_BIT(sig);
    t->signal_mask &= ~UNBLOCKABLE;
    if (a->flags & SA_RESETHAND) a->handler = SIG_DFL;
    t->signal_depth++;
    t->sleep_until = 0;                         /* a sleep that the handler ended does not go on */
    return true;
}

/* Go back to the instruction that made system call `number`, to make it
   again: syscall and int 0x80 are both two bytes long, and the frame still
   has every argument. */
#define CALL_INSTRUCTION 2
static void call_again(struct interrupt_frame *frame, uint64_t number) {
    frame->rip -= CALL_INSTRUCTION;
    frame->rax = number;
}

void signal_deliver(struct interrupt_frame *frame) {
    signal_deliver_interrupted(frame, 0, RESTART_NEVER);
}

void signal_deliver_interrupted(struct interrupt_frame *frame, uint64_t number, enum call_restart restart) {
    struct thread *t = thread_current();
    if ((frame->cs & 3) != 3) return;
    for (;;) {
        /* Look once: another CPU's SIGCONT may take a stop signal back at any
           moment, and the first bit of nothing would be signal 1, SIGHUP. */
        uint32_t ready = t->signals_pending & ~(t->signal_mask & ~UNBLOCKABLE);
        if (ready == 0) break;
        int sig = __builtin_ctz(ready) + 1;
        uint64_t handler = thread_process(t)->signal_actions[sig].handler;
        bool passed = t->trace_passed & SIG_BIT(sig);           /* a debugger knows of it */
        t->trace_passed &= ~SIG_BIT(sig);
        bool ignored = handler == SIG_IGN || (handler == SIG_DFL && default_ignores(sig));
        if (trace_active(thread_process(t)) && sig != SIGKILL && !(ignored && sig != SIGSTOP)) {
            if (!passed) {
                __atomic_and_fetch(&t->signals_pending, ~SIG_BIT(sig), __ATOMIC_SEQ_CST);
                trace_signal_self(sig);         /* it may come back, or another */
                if (thread_killed_by(t)) exit_program_signal(thread_killed_by(t));
                continue;
            }
            /* A stop is only for the debugger: it stops the program itself. */
            if (default_stops(sig) && (handler == SIG_DFL || sig == SIGSTOP)) {
                __atomic_and_fetch(&t->signals_pending, ~SIG_BIT(sig), __ATOMIC_SEQ_CST);
                continue;
            }
        }
        if (default_stops(sig) && (handler == SIG_DFL || sig == SIGSTOP)) {
            thread_stop_self(sig);              /* back here after SIGCONT */
            if (thread_killed_by(t)) exit_program_signal(thread_killed_by(t));
            continue;
        }
        __atomic_and_fetch(&t->signals_pending, ~SIG_BIT(sig), __ATOMIC_SEQ_CST);
        if (sig == SIGKILL) exit_program_signal(SIGKILL);
        if (handler == SIG_IGN) continue;
        if (handler == SIG_DFL) {
            if (default_ignores(sig)) continue;
            exit_program_signal(sig);
        }
        /* The handler's sigreturn goes to where the frame says now. */
        if (t->frame_changed) restart = RESTART_NEVER;          /* by a debugger: it says where to go on */
        if (restart == RESTART_CALL && (thread_process(t)->signal_actions[sig].flags & SA_RESTART)) {
            call_again(frame, number);
        }
        if (!enter_handler(t, frame, sig)) exit_program_signal(SIGSEGV);   /* no stack left */
        if (t->trace_step) trace_stepped(frame);    /* a step ends at the handler's start */
        return;                                 /* one handler at a time */
    }
    if (restart != RESTART_NEVER && !t->frame_changed) call_again(frame, number);
}

void signal_return(struct interrupt_frame *frame) {
    struct thread *t = thread_current();
    struct signal_frame sf;
    /* The handler's ret popped the return address: RSP is at saved_mask. */
    if (t->signal_depth == 0 ||
        !copy_from_user(&sf.saved_mask, frame->rsp, sizeof(sf) - sizeof(sf.return_address)) ||
        sf.saved.rip >= USER_SPACE_END || sf.saved.rsp >= USER_SPACE_END) {
        exit_program_signal(SIGSEGV);
    }
    uint64_t cs = frame->cs, ss = frame->ss, vector = frame->vector;
    *frame = sf.saved;
    frame->cs = cs;                             /* still the program's selectors */
    frame->ss = ss;
    frame->vector = vector;
    frame->rflags = (sf.saved.rflags & USER_FLAGS) | FLAG_IF | 0x2;
    t->signal_mask = (uint32_t)sf.saved_mask & ~UNBLOCKABLE;
    t->signal_depth--;
    fpu_signal_restore(sf.fpu_saved != 0, sf.fpu);
    /* RCX and R11 are part of what came back, so sysret (which would
       overwrite them) must not be used: syscall_dispatch tells the
       syscall instruction's exit, once it can no longer move CPUs. */
}

bool signal_fault(int sig) {
    struct thread *t = thread_current();
    uint64_t handler = thread_process(t)->signal_actions[sig].handler;
    if (handler <= SIG_IGN || (t->signal_mask & SIG_BIT(sig))) return false;
    /* Run the handler on the way back to user mode (interrupt_dispatch
       calls signal_deliver). If it returns, the instruction runs again. */
    __atomic_or_fetch(&t->signals_pending, SIG_BIT(sig), __ATOMIC_SEQ_CST);
    return true;
}

int64_t signal_wait_any(void) {
    /* pause and sigsuspend: sleep until a signal comes that is not
       blocked. Then the handler runs on the way out, and the call
       returns -EINTR, as POSIX says. */
    while (!thread_interrupted()) {
        thread_block_interruptible();
    }
    return -EINTR;
}
