#include "pool.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>

struct pool {
    pthread_mutex_t lock;
    pthread_cond_t start, done;
    int threads;
    unsigned round;                     /* one more for each job */
    int busy;                           /* helpers that are not done with it */
    bool end;
    void (*work)(void *context, int part, int thread);
    void *context;
    int parts, next;
    struct helper { struct pool *pool; int number; pthread_t thread; } helpers[MOST_THREADS];
};

static void do_parts(struct pool *p, int thread) {
    for (;;) {
        int part = __atomic_fetch_add(&p->next, 1, __ATOMIC_RELAXED);
        if (part >= p->parts) return;
        p->work(p->context, part, thread);
    }
}

static void *help(void *argument) {
    struct helper *me = argument;
    struct pool *p = me->pool;
    unsigned seen = 0;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (p->round == seen && !p->end) pthread_cond_wait(&p->start, &p->lock);
        if (p->end) break;
        seen = p->round;
        pthread_mutex_unlock(&p->lock);
        do_parts(p, me->number);
        pthread_mutex_lock(&p->lock);
        if (--p->busy == 0) pthread_cond_signal(&p->done);
    }
    pthread_mutex_unlock(&p->lock);
    return NULL;
}

struct pool *pool_new(int threads) {
    struct pool *p = calloc(1, sizeof(*p));
    if (p == NULL) return NULL;
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->start, NULL);
    pthread_cond_init(&p->done, NULL);
    p->threads = 1;
    if (threads > MOST_THREADS) threads = MOST_THREADS;
    for (int i = 1; i < threads; i++) {         /* fewer, if the system has no more */
        struct helper *h = &p->helpers[i];
        h->pool = p;
        h->number = i;
        if (pthread_create(&h->thread, NULL, help, h) != 0) break;
        p->threads++;
    }
    return p;
}

void pool_free(struct pool *p) {
    if (p == NULL) return;
    pthread_mutex_lock(&p->lock);
    p->end = true;
    pthread_cond_broadcast(&p->start);
    pthread_mutex_unlock(&p->lock);
    for (int i = 1; i < p->threads; i++) pthread_join(p->helpers[i].thread, NULL);
    pthread_mutex_destroy(&p->lock);
    pthread_cond_destroy(&p->start);
    pthread_cond_destroy(&p->done);
    free(p);
}

int pool_threads(const struct pool *p) {
    return p->threads;
}

void pool_run(struct pool *p, int parts, void (*work)(void *context, int part, int thread), void *context) {
    pthread_mutex_lock(&p->lock);
    p->work = work;
    p->context = context;
    p->parts = parts;
    p->next = 0;
    p->busy = p->threads - 1;
    p->round++;
    if (p->busy) pthread_cond_broadcast(&p->start);
    pthread_mutex_unlock(&p->lock);
    do_parts(p, 0);
    pthread_mutex_lock(&p->lock);
    while (p->busy) pthread_cond_wait(&p->done, &p->lock);
    pthread_mutex_unlock(&p->lock);
}
