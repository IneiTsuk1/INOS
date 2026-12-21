#include "signal.h"
#include "cpu.h"
#include "idt.h"
#include "syscall.h"
#include "thread.h"
#include "user.h"

/* What the kernel leaves on the program's stack for a handler: the
   address the handler returns to (the trampoline), and the interrupted
   context that sigreturn puts back. */
struct signal_frame {
    uint64_t return_address;
    struct interrupt_frame saved;
};

/* Flags a program may set for itself: carry, parity, adjust, zero, sign,
   direction, overflow and alignment check. Not the trap flag, IOPL or NT;
   and interrupts stay on. */
#define USER_FLAGS  0x40CD5ull
#define FLAG_IF     0x200ull
#define FLAG_DF     0x400ull
#define FLAG_TF     0x100ull

int64_t signal_set_handler(uint64_t sig, uint64_t handler, uint64_t trampoline) {
    struct thread *t = thread_current();
    if (sig == 0 || sig >= 32 || sig == SIGKILL) return -1;
    if (handler > SIG_IGN && (handler >= USER_SPACE_END || trampoline >= USER_SPACE_END ||
                              trampoline == 0)) {
        return -1;
    }
    int64_t old = (int64_t)t->signal_handlers[sig];
    t->signal_handlers[sig] = handler;
    if (handler > SIG_IGN) t->signal_trampoline = trampoline;
    if (handler == SIG_IGN) __atomic_and_fetch(&t->signals_pending, ~(1u << sig), __ATOMIC_SEQ_CST);
    return old;
}

int64_t signal_kill(uint64_t id, uint64_t sig) {
    if (sig == 0 || sig >= 32 || id > 0x7FFFFFFF) return -1;
    return thread_signal((int)id, (int)sig) ? 0 : -1;
}

void signal_deliver(struct interrupt_frame *frame) {
    struct thread *t = thread_current();
    if (!thread_signal_pending(t) || (frame->cs & 3) != 3) return;
    uint32_t pending = t->signals_pending;
    int sig = __builtin_ctz(pending);
    __atomic_and_fetch(&t->signals_pending, ~(1u << sig), __ATOMIC_SEQ_CST);
    uint64_t handler = t->signal_handlers[sig];
    if (handler == SIG_IGN) return;
    if (handler == SIG_DFL) exit_program(128 + sig);   /* as Unix shells report it */

    /* Below the red zone (128 bytes a leaf function may use without moving
       RSP), and aligned as at a call: RSP + 8 a multiple of 16. */
    struct signal_frame sf = { t->signal_trampoline, *frame };
    uint64_t sp = ((frame->rsp - 128 - sizeof(sf)) & ~15ull) - 8;
    if (!copy_to_user(sp, &sf, sizeof(sf))) exit_program(139);   /* no stack left */
    frame->rip = handler;
    frame->rdi = (uint64_t)sig;
    frame->rsp = sp;
    frame->rflags &= ~(FLAG_DF | FLAG_TF);       /* as the ABI expects at a call */
    t->in_signal_handler = true;                 /* hold others until sigreturn */
}

void signal_return(struct interrupt_frame *frame) {
    struct thread *t = thread_current();
    struct interrupt_frame saved;
    /* The handler's ret popped the return address: RSP is at `saved`. */
    if (!t->in_signal_handler || !copy_from_user(&saved, frame->rsp, sizeof(saved)) ||
        saved.rip >= USER_SPACE_END || saved.rsp >= USER_SPACE_END) {
        exit_program(139);
    }
    uint64_t cs = frame->cs, ss = frame->ss, vector = frame->vector;
    *frame = saved;
    frame->cs = cs;                              /* still the program's selectors */
    frame->ss = ss;
    frame->vector = vector;
    frame->rflags = (saved.rflags & USER_FLAGS) | FLAG_IF | 0x2;
    t->in_signal_handler = false;
    /* RCX and R11 are part of what came back: sysret would overwrite them. */
    cpu_current()->syscall_iretq = 1;
}
