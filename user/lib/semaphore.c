/* Semaphores on futexes. The value and the number of waiters share one 64-bit
   word, so that sem_post learns in the same step that adds one whether to
   wake anybody: after that step a waiter may take it, and free the
   semaphore, so sem_post must not look at it again. (As glibc does.) */
#include "libc.h"
#include "semaphore.h"
#include "sys/syscall.h"

#define SEM_WAITER_ (1ull << 32)
#define VALUE(state) ((uint32_t)(state))

/* The half of the word with the value: x86 is little-endian. */
static volatile int *value_word(sem_t *s) {
    return (volatile int *)&s->state;
}

static int fail(int error) {
    errno = error;
    return -1;
}

int sem_init(sem_t *s, int shared, unsigned value) {
    if (value > SEM_VALUE_MAX) return fail(EINVAL);
    s->shared = shared != 0;
    s->ready = 1;
    __atomic_store_n(&s->state, value, __ATOMIC_RELEASE);
    return 0;
}

int sem_destroy(sem_t *s) {
    (void)s;
    return 0;
}

int sem_getvalue(sem_t *s, int *value) {
    *value = (int)VALUE(__atomic_load_n(&s->state, __ATOMIC_ACQUIRE));
    return 0;
}

/* Take one if there is one; `waiting`: and stop being counted as a waiter. */
static bool take(sem_t *s, bool waiting) {
    uint64_t state = __atomic_load_n(&s->state, __ATOMIC_RELAXED);
    while (VALUE(state) > 0) {
        if (__atomic_compare_exchange_n(&s->state, &state, state - 1 - (waiting ? SEM_WAITER_ : 0), false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
    }
    return false;
}

int sem_trywait(sem_t *s) {
    return take(s, false) ? 0 : fail(EAGAIN);
}

/* How long until `until`: false if it is past. */
static bool time_left(const struct timespec *until, struct timespec *left) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    left->tv_sec = until->tv_sec - now.tv_sec;
    left->tv_nsec = until->tv_nsec - now.tv_nsec;
    if (left->tv_nsec < 0) {
        left->tv_nsec += 1000000000;
        left->tv_sec--;
    }
    return left->tv_sec >= 0 && (left->tv_sec > 0 || left->tv_nsec > 0);
}

int sem_timedwait(sem_t *s, const struct timespec *until) {
    if (take(s, false)) return 0;
    if (until && (until->tv_nsec < 0 || until->tv_nsec >= 1000000000)) return fail(EINVAL);
    int op = FUTEX_WAIT | (s->shared ? 0 : FUTEX_PRIVATE_FLAG), error = 0;
    __atomic_fetch_add(&s->state, SEM_WAITER_, __ATOMIC_RELAXED);
    while (!take(s, true)) {
        if (error) {                            /* nothing came with the signal, or in time */
            __atomic_fetch_sub(&s->state, SEM_WAITER_, __ATOMIC_RELAXED);
            return fail(error);
        }
        struct timespec left;
        if (until && !time_left(until, &left)) {
            error = ETIMEDOUT;
            continue;
        }
        if (futex(value_word(s), op, 0, until ? &left : NULL) < 0 && errno == EINTR) error = EINTR;
    }
    return 0;
}

int sem_wait(sem_t *s) {
    return sem_timedwait(s, NULL);
}

int sem_post(sem_t *s) {
    int op = FUTEX_WAKE | (s->shared ? 0 : FUTEX_PRIVATE_FLAG);
    uint64_t state = __atomic_load_n(&s->state, __ATOMIC_RELAXED);
    do {
        if (VALUE(state) == SEM_VALUE_MAX) return fail(EOVERFLOW);
    } while (!__atomic_compare_exchange_n(&s->state, &state, state + 1, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    if (state >= SEM_WAITER_) {
        int error = errno;                      /* it may be unmapped by now: no failure of ours */
        futex(value_word(s), op, 1, NULL);
        errno = error;
    }
    return 0;
}

/* ---- Names: each is a shared memory object, "/sem.NAME" ---- */

/* POSIX: opening one twice gives the same address. */
struct named {
    struct named *next;
    sem_t *sem;
    int opened;
    bool unlinked;                              /* by us: the name means another one now */
    char object[32];
};

static struct named *all_named;
static pthread_mutex_t named_lock = PTHREAD_MUTEX_INITIALIZER;

static bool object_name(const char *name, char object[32]) {
    if (name[0] != '/' || name[1] == '\0' || strchr(name + 1, '/')) {
        errno = EINVAL;
        return false;
    }
    if (snprintf(object, 32, "/sem.%s", name + 1) >= 32) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

/* Another program may have made it just now, and not be done. */
static bool wait_until_ready(int fd, sem_t **s) {
    struct stat st;
    for (int i = 0; i < 1000; i++) {
        if (*s == NULL && fstat(fd, &st) == 0 && st.st_size >= (off_t)sizeof(sem_t)) {
            *s = mmap(NULL, sizeof(sem_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (*s == MAP_FAILED) {
                *s = NULL;
                return false;
            }
        }
        if (*s && __atomic_load_n(&(*s)->ready, __ATOMIC_ACQUIRE)) return true;
        usleep(1000);
    }
    errno = EINVAL;                             /* its maker ended halfway */
    return false;
}

static sem_t *open_object(const char *object, int flags, mode_t mode, unsigned value) {
    for (;;) {
        int fd = flags & O_CREAT ? shm_open(object, O_RDWR | O_CREAT | O_EXCL, mode) : -1;
        sem_t *s = NULL;
        bool ok;
        if (fd >= 0) {
            ok = ftruncate(fd, sizeof(sem_t)) == 0;
            s = ok ? mmap(NULL, sizeof(sem_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : NULL;
            if (s == MAP_FAILED) s = NULL;
            ok = s != NULL;
            if (ok) {
                s->shared = 1;
                s->state = value;
                __atomic_store_n(&s->ready, 1, __ATOMIC_RELEASE);
            } else {
                int error = errno;
                shm_unlink(object);
                errno = error;
            }
        } else {
            if ((flags & O_CREAT) && ((flags & O_EXCL) || errno != EEXIST)) return SEM_FAILED;
            fd = shm_open(object, O_RDWR, 0);
            if (fd < 0 && errno == ENOENT && (flags & O_CREAT)) continue;      /* unlinked meanwhile */
            if (fd < 0) return SEM_FAILED;
            ok = wait_until_ready(fd, &s);
        }
        int error = errno;
        if (!ok && s) munmap(s, sizeof(sem_t));
        close(fd);
        errno = error;
        return ok ? s : SEM_FAILED;
    }
}

sem_t *sem_open(const char *name, int flags, ...) {
    char object[32];
    mode_t mode = 0;
    unsigned value = 0;
    if (flags & O_CREAT) {
        va_list list;
        va_start(list, flags);
        mode = va_arg(list, mode_t);
        value = va_arg(list, unsigned);
        va_end(list);
    }
    if (value > SEM_VALUE_MAX) {
        errno = EINVAL;
        return SEM_FAILED;
    }
    if (!object_name(name, object)) return SEM_FAILED;
    pthread_mutex_lock(&named_lock);
    struct named *n = all_named;
    while (n && (n->unlinked || strcmp(n->object, object) != 0)) n = n->next;
    sem_t *s = SEM_FAILED;
    if (n && (flags & O_CREAT) && (flags & O_EXCL)) {
        errno = EEXIST;
    } else if (n) {
        n->opened++;
        s = n->sem;
    } else if ((n = calloc(1, sizeof(*n))) != NULL) {
        s = open_object(object, flags, mode, value);
        if (s == SEM_FAILED) {
            free(n);
        } else {
            n->sem = s;
            n->opened = 1;
            memcpy(n->object, object, sizeof(object));
            n->next = all_named;
            all_named = n;
        }
    }
    pthread_mutex_unlock(&named_lock);
    return s;
}

int sem_close(sem_t *s) {
    pthread_mutex_lock(&named_lock);
    struct named **link = &all_named, *gone = NULL;
    while (*link && (*link)->sem != s) link = &(*link)->next;
    bool found = *link != NULL;
    if (found && --(*link)->opened == 0) {
        gone = *link;
        *link = gone->next;
    }
    pthread_mutex_unlock(&named_lock);
    if (gone) munmap(gone->sem, sizeof(sem_t));
    free(gone);
    return found ? 0 : fail(EINVAL);
}

int sem_unlink(const char *name) {
    char object[32];
    if (!object_name(name, object)) return -1;
    pthread_mutex_lock(&named_lock);
    int result = shm_unlink(object);
    for (struct named *n = all_named; n && result == 0; n = n->next) {
        if (strcmp(n->object, object) == 0) n->unlinked = true;
    }
    pthread_mutex_unlock(&named_lock);
    return result;
}
