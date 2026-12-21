/* Signals. The kernel enters a handler as if the program had called it,
   with a return address that points here: the restorer, which asks the
   kernel to put the interrupted registers and signal mask back (sigreturn). */
#include "libc.h"
#include "sys/syscall.h"

void __signal_restorer(void);
__asm__(".text\n"
        ".global __signal_restorer\n"
        "__signal_restorer:\n"
        "    mov $96, %eax\n"            /* SYS_SIGRETURN; never returns */
        "    syscall\n"
        "    ud2\n");
_Static_assert(SYS_SIGRETURN == 96, "the restorer above has the number in it");

int sigaction(int sig, const struct sigaction *act, struct sigaction *old) {
    struct inos_sigaction k, kold;
    if (act) {
        k.handler = (uint64_t)act->sa_handler;
        k.mask = act->sa_mask;
        k.flags = (uint64_t)(uint32_t)act->sa_flags;
        k.restorer = (uint64_t)__signal_restorer;
    }
    long r = __syscall3(SYS_SIGACTION, sig, act ? (long)&k : 0, old ? (long)&kold : 0);
    if (__syscall_ret(r) < 0) return -1;
    if (old) {
        old->sa_handler = (sighandler_t)kold.handler;
        old->sa_mask = kold.mask;
        old->sa_flags = (int)kold.flags;
    }
    return 0;
}

sighandler_t signal(int sig, sighandler_t handler) {
    struct sigaction act = { handler, 0, SA_RESTART }, old;
    if (sigaction(sig, &act, &old) < 0) return SIG_ERR;
    return old.sa_handler;
}

int kill(pid_t pid, int sig) {
    return (int)__syscall_ret(__syscall2(SYS_KILL, pid, sig));
}

int killpg(pid_t pgid, int sig) {
    if (pgid <= 1) {
        errno = EINVAL;
        return -1;
    }
    return kill(-pgid, sig);
}

int raise(int sig) {
    return kill(getpid(), sig);
}

int sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    return (int)__syscall_ret(__syscall3(SYS_SIGPROCMASK, how, (long)set, (long)old));
}

int sigpending(sigset_t *set) {
    return (int)__syscall_ret(__syscall1(SYS_SIGPENDING, set));
}

int sigsuspend(const sigset_t *mask) {
    return (int)__syscall_ret(__syscall1(SYS_SIGSUSPEND, mask));
}

int sigaltstack(const stack_t *ss, stack_t *old) {
    struct inos_stack k, kold;
    if (ss) {
        k.ss_sp = (uint64_t)ss->ss_sp;
        k.ss_flags = ss->ss_flags;
        k.unused = 0;
        k.ss_size = ss->ss_size;
    }
    long r = __syscall2(SYS_SIGALTSTACK, ss ? (long)&k : 0, old ? (long)&kold : 0);
    if (__syscall_ret(r) < 0) return -1;
    if (old) {
        old->ss_sp = (void *)kold.ss_sp;
        old->ss_flags = kold.ss_flags;
        old->ss_size = kold.ss_size;
    }
    return 0;
}

static int bad_signal(int sig) {
    if (sig > 0 && sig < NSIG) return 0;
    errno = EINVAL;
    return -1;
}

int sigemptyset(sigset_t *set) { *set = 0; return 0; }
int sigfillset(sigset_t *set) { *set = (1ull << (NSIG - 1)) - 1; return 0; }

int sigaddset(sigset_t *set, int sig) {
    if (bad_signal(sig)) return -1;
    *set |= 1ull << (sig - 1);
    return 0;
}

int sigdelset(sigset_t *set, int sig) {
    if (bad_signal(sig)) return -1;
    *set &= ~(1ull << (sig - 1));
    return 0;
}

int sigismember(const sigset_t *set, int sig) {
    if (bad_signal(sig)) return -1;
    return (*set >> (sig - 1)) & 1;
}
