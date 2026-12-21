#include "pipe.h"
#include "inos/errno.h"
#include "heap.h"
#include "lock.h"
#include "string.h"
#include "thread.h"

#define PIPE_SIZE 4096

struct pipe {
    struct lock lock;               /* guards everything below */
    uint8_t buffer[PIPE_SIZE];      /* a ring: `count` bytes from `head` on */
    uint32_t head, count;
    int readers, writers;           /* open ends of each kind */
    struct wait_queue wait_read;    /* waiting for bytes */
    struct wait_queue wait_write;   /* waiting for room */
};

struct pipe *pipe_create(void) {
    struct pipe *p = kmalloc(sizeof(*p));
    if (p == NULL) return NULL;
    memset(p, 0, sizeof(*p));
    p->readers = p->writers = 1;
    return p;
}

void pipe_add_end(struct pipe *p, bool writer) {
    lock_acquire(&p->lock);
    if (writer) p->writers++;
    else p->readers++;
    lock_release(&p->lock);
}

void pipe_close(struct pipe *p, bool writer) {
    lock_acquire(&p->lock);
    if (writer) p->writers--;
    else p->readers--;
    /* Waiters on the other side may have to give up now: end of file for
       readers when the last writer goes, an error for writers when the
       last reader does. */
    wait_queue_wake_all(writer ? &p->wait_read : &p->wait_write);
    bool unused = p->readers == 0 && p->writers == 0;
    lock_release(&p->lock);
    if (unused) kfree(p);
}

/* Wait on `q` with the lock held; returns with it held. False if interrupted. */
static bool wait_on(struct pipe *p, struct wait_queue *q) {
    struct thread *me = thread_current();
    wait_queue_add(q, me);
    lock_release(&p->lock);
    bool ok = thread_block_interruptible();
    lock_acquire(&p->lock);
    wait_queue_remove(q, me);
    return ok;
}

int64_t pipe_read(struct pipe *p, void *buffer, uint64_t length, bool nonblock) {
    uint8_t *out = buffer;
    lock_acquire(&p->lock);
    while (p->count == 0) {
        if (p->writers == 0) {          /* empty, and nobody can fill it: end of file */
            lock_release(&p->lock);
            return 0;
        }
        if (nonblock) {
            lock_release(&p->lock);
            return -EAGAIN;
        }
        if (!wait_on(p, &p->wait_read)) {
            lock_release(&p->lock);
            return -EINTR;
        }
    }
    uint64_t n = length < p->count ? length : p->count;
    for (uint64_t i = 0; i < n; i++) out[i] = p->buffer[(p->head + i) % PIPE_SIZE];
    p->head = (uint32_t)((p->head + n) % PIPE_SIZE);
    p->count -= (uint32_t)n;
    wait_queue_wake_all(&p->wait_write);           /* there is room now */
    lock_release(&p->lock);
    return (int64_t)n;
}

int64_t pipe_write(struct pipe *p, const void *data, uint64_t length, bool nonblock) {
    const uint8_t *in = data;
    uint64_t done = 0;
    int64_t error = 0;
    lock_acquire(&p->lock);
    while (done < length) {
        if (p->readers == 0) {                     /* nobody will ever read it */
            error = -EPIPE;
            break;
        }
        if (p->count == PIPE_SIZE) {
            if (nonblock) {
                error = -EAGAIN;
                break;
            }
            if (!wait_on(p, &p->wait_write)) {
                error = -EINTR;
                break;
            }
            continue;
        }
        uint64_t room = PIPE_SIZE - p->count;
        uint64_t n = length - done < room ? length - done : room;
        uint32_t tail = (p->head + p->count) % PIPE_SIZE;
        for (uint64_t i = 0; i < n; i++) p->buffer[(tail + i) % PIPE_SIZE] = in[done + i];
        p->count += (uint32_t)n;
        done += n;
        wait_queue_wake_all(&p->wait_read);        /* there are bytes now */
    }
    lock_release(&p->lock);
    return done > 0 ? (int64_t)done : error;
}
