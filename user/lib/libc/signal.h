/* POSIX signals. The kernel runs a handler on the program's stack (or
   its sigaltstack), then the library's restorer calls sigreturn. */
#pragma once
#include <stdint.h>
#include "sys/types.h"
#include "inos/abi.h"           /* SIG..., SA_..., SIG_BLOCK ... */

typedef uint64_t sigset_t;      /* bit sig-1 for signal sig */
typedef void (*sighandler_t)(int);
typedef int sig_atomic_t;

#undef SIG_DFL
#undef SIG_IGN
#define SIG_DFL ((sighandler_t)0)
#define SIG_IGN ((sighandler_t)1)
#define SIG_ERR ((sighandler_t)-1)

struct sigaction {
    sighandler_t sa_handler;
    sigset_t sa_mask;
    int sa_flags;
};

typedef struct {
    void *ss_sp;
    int ss_flags;
    size_t ss_size;
} stack_t;
#define SIGSTKSZ 8192

int sigaction(int sig, const struct sigaction *act, struct sigaction *old);
sighandler_t signal(int sig, sighandler_t handler);
int kill(pid_t pid, int sig);
int killpg(pid_t pgid, int sig);
int raise(int sig);
int sigprocmask(int how, const sigset_t *set, sigset_t *old);
int sigpending(sigset_t *set);
int sigsuspend(const sigset_t *mask);
int sigaltstack(const stack_t *ss, stack_t *old);

int sigemptyset(sigset_t *set);
int sigfillset(sigset_t *set);
int sigaddset(sigset_t *set, int sig);
int sigdelset(sigset_t *set, int sig);
int sigismember(const sigset_t *set, int sig);

/* The old names inos programs used. */
typedef sighandler_t signal_handler;
#define SIG_DFL_HANDLER SIG_DFL
#define SIG_IGN_HANDLER SIG_IGN
