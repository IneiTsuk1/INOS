#pragma once
#include <stddef.h>
#include <stdint.h>
#include "inos/abi.h"           /* FUTEX_WAIT, FUTEX_WAKE, struct timespec */

/* Threads, as POSIX's pthreads, on inos's own calls (thread_spawn,
   thread_exit, futex: docs/syscalls.md). A program's threads share its
   memory, files and signal handlers; each has its own stack, registers,
   signal mask and errno.

   Not here yet: attributes (pass NULL), detached threads, cancellation,
   thread-specific keys, and fork handlers (fork in a program with threads
   copies only the calling thread, as POSIX says; a lock another thread
   held stays held in the child). */

/* Each thread's own block: FS points at it (%fs:0 is `self`). The
   library's; programs use the functions below. */
struct __pthread {
    struct __pthread *self;
    int errno_value;
    volatile int tid;                   /* the kernel's: 0 once the thread ended */
    void *(*start)(void *);
    void *arg;
    void *result;
    void *stack;                        /* mmap'd; freed by pthread_join */
    size_t stack_size;
};

typedef struct __pthread *pthread_t;
typedef struct { int unused; } pthread_attr_t;

/* A mutex: 0 free, 1 held, 2 held with waiters (sleeping on the futex). */
typedef struct { volatile int state; } pthread_mutex_t;
typedef struct { int unused; } pthread_mutexattr_t;
#define PTHREAD_MUTEX_INITIALIZER { 0 }

/* A condition: waiters sleep on `sequence`, which signal and broadcast bump. */
typedef struct { volatile int sequence; } pthread_cond_t;
typedef struct { int unused; } pthread_condattr_t;
#define PTHREAD_COND_INITIALIZER { 0 }

#define PTHREAD_STACK_SIZE (256 * 1024)

/* 0 or an error number (EAGAIN, EINVAL...), as POSIX: errno is not set. */
int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg);
int pthread_join(pthread_t thread, void **result);
__attribute__((noreturn)) void pthread_exit(void *result);
pthread_t pthread_self(void);
int pthread_equal(pthread_t a, pthread_t b);

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr);
int pthread_mutex_destroy(pthread_mutex_t *m);
int pthread_mutex_lock(pthread_mutex_t *m);
int pthread_mutex_trylock(pthread_mutex_t *m);
int pthread_mutex_unlock(pthread_mutex_t *m);

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *attr);
int pthread_cond_destroy(pthread_cond_t *c);
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int pthread_cond_signal(pthread_cond_t *c);
int pthread_cond_broadcast(pthread_cond_t *c);

/* The kernel's id of the calling thread (the first one's is getpid()). */
int gettid(void);

/* The raw futex call: FUTEX_WAIT (sleep while *word == value, up to
   `timeout`, NULL for no limit) or FUTEX_WAKE (wake up to `value`). */
long futex(volatile int *word, int op, int value, const struct timespec *timeout);

/* For __libc_start: give the first thread its block. */
void __pthread_init(void);
