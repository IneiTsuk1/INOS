#pragma once
#include <stdbool.h>
#include <stdint.h>

/* An eventfd: a 64-bit counter behind a descriptor. A write adds to it, and
   a read takes it (all of it, or 1 if it was made as a semaphore), waiting
   while it is 0. poll can wait for it, so one thread can wake another
   that waits for descriptors. The system calls are in syscall.c. */

struct eventfd;

/* NULL if out of memory. */
struct eventfd *eventfd_create(uint64_t value, bool semaphore);
void eventfd_free(struct eventfd *e);

/* 0, -EAGAIN if it would have to wait and `nonblock` says not to, or -EINTR. */
int64_t eventfd_read(struct eventfd *e, bool nonblock, uint64_t *value);

/* The same; it waits while the sum would not fit. -EINVAL for UINT64_MAX. */
int64_t eventfd_write(struct eventfd *e, bool nonblock, uint64_t value);

/* For poll: POLLIN if a read would not wait, POLLOUT if a write of 1 would not. */
int eventfd_poll(struct eventfd *e);
