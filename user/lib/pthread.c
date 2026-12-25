/* pthreads on inos's thread_spawn, thread_exit and futex calls
   (pthread.h). */
#include "libc.h"
#include "sys/syscall.h"

static struct __pthread first_thread;          /* main's block */

void __pthread_init(void) {
    first_thread.self = &first_thread;
    first_thread.tid = (int)__syscall0(SYS_GETTID);
    __syscall1(SYS_SET_TLS, &first_thread);
}

pthread_t pthread_self(void) {
    struct __pthread *self;
    __asm__ ("mov %%fs:0, %0" : "=r"(self));
    return self;
}

int *__errno_location(void) {
    return &pthread_self()->errno_value;
}

int pthread_equal(pthread_t a, pthread_t b) {
    return a == b;
}

int gettid(void) {
    return (int)__syscall0(SYS_GETTID);
}

long futex(volatile int *word, int op, int value, const struct timespec *timeout) {
    return __syscall_ret(__syscall4(SYS_FUTEX, (long)word, op, value, (long)timeout));
}

/* ---- Threads ---- */

/* Where a new thread starts: run its function, end with its result. */
static __attribute__((noreturn)) void thread_start(struct __pthread *self) {
    pthread_exit(self->start(self->arg));
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg) {
    (void)attr;
    struct __pthread *t = calloc(1, sizeof(*t));
    if (t == NULL) return EAGAIN;
    t->self = t;
    t->start = start;
    t->arg = arg;
    t->stack_size = PTHREAD_STACK_SIZE;
    t->stack = mmap(NULL, t->stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t->stack == MAP_FAILED) {
        free(t);
        return EAGAIN;
    }
    /* As if thread_start had been called: RSP + 8 a multiple of 16. */
    uintptr_t top = ((uintptr_t)t->stack + t->stack_size) & ~(uintptr_t)15;
    *(uint64_t *)(top - 8) = 0;                 /* the return address it never uses */
    /* The kernel writes the id into t->tid before the thread starts, and
       0 when it ends: pthread_join sleeps on it. */
    long id = __syscall6(SYS_THREAD_SPAWN, (long)thread_start, (long)(top - 8), (long)t, (long)t,
                         (long)&t->tid, 0);
    if (id < 0) {
        munmap(t->stack, t->stack_size);
        free(t);
        return (int)-id;
    }
    *thread = t;
    return 0;
}

void pthread_exit(void *result) {
    struct __pthread *self = pthread_self();
    self->result = result;
    /* The first thread waits in the kernel for the others, then the
       program ends with 0. Another thread just ends (its tid goes to 0). */
    for (;;) __syscall0(SYS_THREAD_EXIT);       /* again after a signal's handler */
}

int pthread_join(pthread_t t, void **result) {
    if (t == NULL || t == pthread_self()) return EINVAL;
    for (;;) {
        int tid = t->tid;
        if (tid == 0) break;
        futex(&t->tid, FUTEX_WAIT_PRIVATE, tid, NULL);
    }
    if (result) *result = t->result;
    if (t != &first_thread) {
        munmap(t->stack, t->stack_size);
        free(t);
    }
    return 0;
}

/* ---- Mutexes (Drepper, "Futexes Are Tricky": mutex 2) ---- */

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr) {
    (void)attr;
    m->state = 0;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *m) {
    return m->state ? EBUSY : 0;
}

int pthread_mutex_trylock(pthread_mutex_t *m) {
    int free_state = 0;
    return __atomic_compare_exchange_n(&m->state, &free_state, 1, false, __ATOMIC_ACQUIRE,
                                       __ATOMIC_RELAXED) ? 0 : EBUSY;
}

int pthread_mutex_lock(pthread_mutex_t *m) {
    int c = 0;
    if (__atomic_compare_exchange_n(&m->state, &c, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return 0;                               /* it was free: the usual case, no call */
    }
    /* Held: say there is a waiter (2), and sleep until it looks free. */
    if (c != 2) c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        __syscall4(SYS_FUTEX, (long)&m->state, FUTEX_WAIT_PRIVATE, 2, 0);
        c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    }
    return 0;
}

int pthread_mutex_unlock(pthread_mutex_t *m) {
    if (__atomic_fetch_sub(&m->state, 1, __ATOMIC_RELEASE) != 1) {
        __atomic_store_n(&m->state, 0, __ATOMIC_RELEASE);      /* there were waiters: */
        __syscall4(SYS_FUTEX, (long)&m->state, FUTEX_WAKE_PRIVATE, 1, 0);   /* wake one */
    }
    return 0;
}

/* ---- Conditions ---- */

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *attr) {
    (void)attr;
    c->sequence = 0;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *c) {
    (void)c;
    return 0;
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    /* A signal after we read the sequence changes it: then the futex
       wait returns at once, and nothing is lost. Callers loop on their
       condition, as POSIX asks (a wake-up may be spurious). */
    int seen = __atomic_load_n(&c->sequence, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(m);
    __syscall4(SYS_FUTEX, (long)&c->sequence, FUTEX_WAIT_PRIVATE, seen, 0);
    pthread_mutex_lock(m);
    return 0;
}

int pthread_cond_signal(pthread_cond_t *c) {
    __atomic_add_fetch(&c->sequence, 1, __ATOMIC_RELEASE);
    __syscall4(SYS_FUTEX, (long)&c->sequence, FUTEX_WAKE_PRIVATE, 1, 0);
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t *c) {
    __atomic_add_fetch(&c->sequence, 1, __ATOMIC_RELEASE);
    __syscall4(SYS_FUTEX, (long)&c->sequence, FUTEX_WAKE_PRIVATE, 0x7FFFFFFF, 0);
    return 0;
}
