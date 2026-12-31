/* System calls for signals. signal.c does the work. */
#include "syscall_internal.h"
#include "signal.h"
#include "thread.h"
#include "timer.h"

int64_t sys_kill(struct interrupt_frame *f) {
    return signal_kill((int64_t)ARG1, ARG2);
}

int64_t sys_sigaction(struct interrupt_frame *f) {
    struct inos_sigaction act, old;
    if (ARG2 && !copy_from_user(&act, ARG2, sizeof(act))) return -EFAULT;
    int64_t error = signal_action((int)ARG1, ARG2 ? &act : NULL, ARG3 ? &old : NULL);
    if (error) return error;
    if (ARG3 && !copy_to_user(ARG3, &old, sizeof(old))) return -EFAULT;
    return 0;
}

int64_t sys_sigprocmask(struct interrupt_frame *f) {
    uint64_t set, old;
    if (ARG2 && !copy_from_user(&set, ARG2, sizeof(set))) return -EFAULT;
    int64_t error = signal_procmask((int)ARG1, ARG2 ? &set : NULL, &old);
    if (error) return error;
    if (ARG3 && !copy_to_user(ARG3, &old, sizeof(old))) return -EFAULT;
    return 0;
}

int64_t sys_sigpending(struct interrupt_frame *f) {
    struct thread *t = thread_current();
    uint64_t set = t->signals_pending & t->signal_mask;     /* blocked and waiting */
    return copy_to_user(ARG1, &set, sizeof(set)) ? 0 : -EFAULT;
}

int64_t sys_sigsuspend(struct interrupt_frame *f) {
    struct thread *t = thread_current();
    uint64_t mask;
    if (!copy_from_user(&mask, ARG1, sizeof(mask))) return -EFAULT;
    t->saved_mask = t->signal_mask;             /* the handler's sigreturn puts it back */
    t->saved_mask_valid = true;
    t->signal_mask = (uint32_t)mask & ~UNBLOCKABLE;
    return signal_wait_any();
}

int64_t sys_sigaltstack(struct interrupt_frame *f) {
    struct inos_stack ss, old;
    if (ARG1 && !copy_from_user(&ss, ARG1, sizeof(ss))) return -EFAULT;
    int64_t error = signal_altstack(ARG1 ? &ss : NULL, ARG2 ? &old : NULL, f->rsp);
    if (error) return error;
    if (ARG2 && !copy_to_user(ARG2, &old, sizeof(old))) return -EFAULT;
    return 0;
}

int64_t sys_pause(struct interrupt_frame *f) {
    (void)f;
    return signal_wait_any();
}

int64_t sys_alarm(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint64_t now = timer_ticks();
    uint64_t left = t->alarm_tick > now ? (t->alarm_tick - now + 99) / 100 : 0;   /* seconds */
    uint64_t seconds = ARG1 < UINT32_MAX ? ARG1 : UINT32_MAX;      /* 136 years: no overflow */
    thread_set_alarm(t, seconds ? now + seconds * 100 : 0);     /* 100 ticks a second */
    return (int64_t)left;
}
