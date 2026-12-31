#include "eventfd.h"
#include "heap.h"
#include "inos/abi.h"
#include "inos/errno.h"
#include "lock.h"
#include "poll.h"
#include "string.h"
#include "thread.h"

#define COUNT_MAX (UINT64_MAX - 1)      /* as Linux: the counter never gets past this */

struct eventfd {
    struct lock lock;                   /* guards everything below */
    uint64_t count;
    bool semaphore;
    struct wait_queue readers, writers;
};

struct eventfd *eventfd_create(uint64_t value, bool semaphore) {
    struct eventfd *e = kmalloc(sizeof(*e));
    if (e == NULL) return NULL;
    memset(e, 0, sizeof(*e));
    e->count = value;
    e->semaphore = semaphore;
    return e;
}

/* Its open file is gone: nobody waits on it, since a call that does keeps
   the file (get_file). */
void eventfd_free(struct eventfd *e) {
    kfree(e);
}

int64_t eventfd_read(struct eventfd *e, bool nonblock, uint64_t *value) {
    int64_t result = 0;
    lock_acquire(&e->lock);
    while (e->count == 0 && result == 0) {
        if (nonblock) result = -EAGAIN;
        else if (!wait_queue_sleep(&e->readers, &e->lock)) result = -EINTR;
    }
    if (result == 0) {
        *value = e->semaphore ? 1 : e->count;
        e->count -= *value;
        wait_queue_wake_all(&e->writers);
    }
    lock_release(&e->lock);
    if (result == 0) poll_notify();
    return result;
}

int64_t eventfd_write(struct eventfd *e, bool nonblock, uint64_t value) {
    if (value == UINT64_MAX) return -EINVAL;
    int64_t result = 0;
    lock_acquire(&e->lock);
    while (value > COUNT_MAX - e->count && result == 0) {
        if (nonblock) result = -EAGAIN;
        else if (!wait_queue_sleep(&e->writers, &e->lock)) result = -EINTR;
    }
    if (result == 0) {
        e->count += value;
        if (e->count) wait_queue_wake_all(&e->readers);
    }
    lock_release(&e->lock);
    if (result == 0) poll_notify();
    return result;
}

int eventfd_poll(struct eventfd *e) {
    lock_acquire(&e->lock);
    int r = (e->count > 0 ? POLLIN : 0) | (e->count < COUNT_MAX ? POLLOUT : 0);
    lock_release(&e->lock);
    return r;
}
