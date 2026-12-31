#include "pipe.h"
#include "inos/errno.h"
#include "heap.h"
#include "lock.h"
#include "string.h"
#include "thread.h"
#include "poll.h"
#include "inos/abi.h"

/* 64 KiB, as Linux: a writer can put a whole IO_MAX write in at once, and
   reader and writer take turns far less often. A power of two, so the
   ring wraps with a mask. */
#define PIPE_SIZE 65536u

struct pipe {
    struct lock lock;               /* guards everything below */
    uint8_t *buffer;                /* a ring of PIPE_SIZE: `count` bytes from `head` on */
    uint32_t head, count;
    int readers, writers;           /* open ends of each kind */
    struct wait_queue wait_read;    /* waiting for bytes */
    struct wait_queue wait_write;   /* waiting for room */
};

struct pipe *pipe_create(void) {
    struct pipe *p = kmalloc(sizeof(*p));
    if (p == NULL) return NULL;
    memset(p, 0, sizeof(*p));
    p->buffer = kmalloc(PIPE_SIZE);             /* vmalloc'd: 16 pages, mapped one by one */
    if (p->buffer == NULL) {
        kfree(p);
        return NULL;
    }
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
    poll_notify();                                  /* a hang-up, for poll */
    if (unused) {
        kfree(p->buffer);
        kfree(p);
    }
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
    /* At most two pieces: up to the end of the ring, then from its start. */
    uint64_t first = PIPE_SIZE - p->head < n ? PIPE_SIZE - p->head : n;
    memcpy(out, p->buffer + p->head, first);
    memcpy(out + first, p->buffer, n - first);
    p->head = (uint32_t)((p->head + n) & (PIPE_SIZE - 1));
    p->count -= (uint32_t)n;
    wait_queue_wake_all(&p->wait_write);           /* there is room now */
    lock_release(&p->lock);
    poll_notify();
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
        /* A small write goes in as a whole (POSIX: up to PIPE_BUF bytes), or
           those of several writers would be mixed up when the pipe is full. */
        uint64_t room = PIPE_SIZE - p->count;
        if (room < (length <= PIPE_BUF ? length : 1)) {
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
        uint64_t n = length - done < room ? length - done : room;
        uint32_t tail = (p->head + p->count) & (PIPE_SIZE - 1);
        uint64_t first = PIPE_SIZE - tail < n ? PIPE_SIZE - tail : n;
        memcpy(p->buffer + tail, in + done, first);
        memcpy(p->buffer, in + done + first, n - first);
        p->count += (uint32_t)n;
        done += n;
        wait_queue_wake_all(&p->wait_read);        /* there are bytes now */
    }
    lock_release(&p->lock);
    if (done > 0) poll_notify();
    return done > 0 ? (int64_t)done : error;
}

int pipe_poll(struct pipe *p, bool writer) {
    lock_acquire(&p->lock);
    int r = 0;
    if (writer) {
        if (p->readers == 0) r |= POLLERR;
        else if (PIPE_SIZE - p->count >= PIPE_BUF) r |= POLLOUT;     /* any small write fits */
    } else {
        if (p->count > 0) r |= POLLIN;
        if (p->writers == 0) r |= POLLHUP | (p->count == 0 ? POLLIN : 0);   /* read gives 0: EOF */
    }
    lock_release(&p->lock);
    return r;
}
