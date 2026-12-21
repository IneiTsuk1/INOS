#pragma once
#include <stdbool.h>
#include <stdint.h>

/* A pipe: a 64 KiB buffer between programs. What one writes, another
   reads, in order. A read waits while the pipe is empty (and returns 0,
   end of file, once every writer has closed it); a write waits while it
   is full (and fails once every reader has closed it). Both waits end
   if the program is killed or gets a signal. */

struct pipe;

/* A new pipe with one reader and one writer. NULL if out of memory. */
struct pipe *pipe_create(void);

/* Another descriptor for one end (dup, or a child that inherits it). */
void pipe_add_end(struct pipe *p, bool writer);

/* Close one end. The pipe is freed when both have no users. */
void pipe_close(struct pipe *p, bool writer);

/* Move bytes. With nothing moved: -EINTR if interrupted, -EAGAIN if it
   would have to wait and `nonblock` says not to, and for a write -EPIPE
   once every reader has gone. */
int64_t pipe_read(struct pipe *p, void *buffer, uint64_t length, bool nonblock);
int64_t pipe_write(struct pipe *p, const void *data, uint64_t length, bool nonblock);

/* For poll: POLLIN / POLLOUT / POLLHUP / POLLERR, as this end sees it. */
int pipe_poll(struct pipe *p, bool writer);
