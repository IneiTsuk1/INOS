/* Threads that do a job's parts together. */
#pragma once

#define MOST_THREADS 16

struct pool;

/* `threads` of them, the caller's own included. NULL: not enough memory. */
struct pool *pool_new(int threads);
void pool_free(struct pool *p);
int pool_threads(const struct pool *p);

/* Call work(context, part, thread) for each part from 0 to parts - 1, on whichever thread
   is free (0 to pool_threads - 1), and return when all are done. */
void pool_run(struct pool *p, int parts, void (*work)(void *context, int part, int thread), void *context);
