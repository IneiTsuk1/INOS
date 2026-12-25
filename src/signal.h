#pragma once
#include <stdbool.h>
#include <stdint.h>

struct interrupt_frame;
struct inos_sigaction;
struct inos_stack;

/* Signals: a program can catch one with a handler, which the kernel runs
   as if the program had called it from wherever it was, on its own stack
   (or its sigaltstack). When the handler returns, the C library's restorer
   calls sigreturn, which puts every register, and the signal mask, back
   as they were. Without a handler, a signal ends the program, stops it,
   continues it or is ignored, as POSIX says for each. */

/* sigaction(sig, act or NULL, old or NULL): both already in kernel memory. */
int64_t signal_action(int sig, const struct inos_sigaction *act, struct inos_sigaction *old);

/* sigprocmask(how, set or NULL, old or NULL). */
int64_t signal_procmask(int how, const uint64_t *set, uint64_t *old);

/* kill(id, sig): to a program, or with id 0 or < -1 to a process group.
   sig 0 only checks that it exists. */
int64_t signal_kill(int64_t id, uint64_t sig);

/* sigaltstack(ss or NULL, old or NULL); user_rsp tells whether we are on it. */
int64_t signal_altstack(const struct inos_stack *ss, struct inos_stack *old, uint64_t user_rsp);

/* pause and sigsuspend: wait until a signal that is not blocked comes.
   Always -EINTR. */
int64_t signal_wait_any(void);

/* sigreturn: the end of a handler. Rewrites the whole frame. */
void signal_return(struct interrupt_frame *frame);

/* May a system call that a signal ended with -EINTR start again? */
enum call_restart {
    RESTART_NEVER,
    RESTART_NO_HANDLER,             /* only if no handler ran: it stopped and went on (pause) */
    RESTART_CALL,                   /* also after a handler installed with SA_RESTART */
};

/* On the way back to user mode: if a signal is waiting, take its action:
   enter its handler, or end, stop or ignore. */
void signal_deliver(struct interrupt_frame *frame);

/* The same after system call `number`, which returned -EINTR having done
   nothing: if it may start again, `frame` goes back to the instruction that
   made it, with the registers it had. */
void signal_deliver_interrupted(struct interrupt_frame *frame, uint64_t number, enum call_restart restart);

/* A fault in user mode (SIGSEGV, SIGILL, SIGFPE): true if the program has
   a handler for it, which will run on the way back; false to end it. */
bool signal_fault(int sig);
