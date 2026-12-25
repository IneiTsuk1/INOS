#pragma once
#include <stdint.h>
#include "sys/types.h"
#include "inos/abi.h"           /* struct timespec, O_CREAT, O_EXCL */

/* Semaphores, as POSIX's: sem_wait takes one, waiting while there is none, and
   sem_post gives one back. They cost no system call unless a thread has to
   wait. One made with `shared`, in memory mapped MAP_SHARED, works between
   programs, and so do those from sem_open, which have names. */
typedef struct {
    volatile uint64_t state;    /* the value, and above it (in units of SEM_WAITER_) who waits */
    int shared;
    volatile int ready;         /* sem_open: set once the rest is */
} sem_t;

#define SEM_FAILED    ((sem_t *)0)
#define SEM_VALUE_MAX 0x7FFFFFFF

int sem_init(sem_t *s, int shared, unsigned value);
int sem_destroy(sem_t *s);
int sem_wait(sem_t *s);
int sem_trywait(sem_t *s);                                  /* EAGAIN if there is none */
int sem_timedwait(sem_t *s, const struct timespec *until);  /* CLOCK_REALTIME; ETIMEDOUT */
int sem_post(sem_t *s);
int sem_getvalue(sem_t *s, int *value);

/* By name ("/name", at most 26 characters). With O_CREAT, two more arguments:
   the mode and the first value. It lives until sem_unlink and the last
   sem_close, or the machine stops. */
sem_t *sem_open(const char *name, int flags, ...);
int sem_close(sem_t *s);
int sem_unlink(const char *name);
