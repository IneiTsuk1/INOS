#include "reserve.h"

uint32_t reserve_share(uint64_t runtime, uint64_t period) {
    return (uint32_t)((runtime * RESERVE_WHOLE + period - 1) / period);
}

static void begin(struct reservation *r, uint64_t from) {
    r->deadline = from + r->period;
    r->budget = (int64_t)r->runtime;
}

void reserve_wake(struct reservation *r, uint64_t now) {
    if (now >= r->deadline) {
        begin(r, now);
        return;
    }
    if (r->budget <= 0) return;                 /* used up: it waits for the end of the period */
    /* It slept for a while with budget left. To use all of that before the
       old deadline would take more than its share of the CPU, at the cost
       of other reservations: then its period begins anew. */
    if ((unsigned __int128)(uint64_t)r->budget * r->period >
        (unsigned __int128)(r->deadline - now) * r->runtime) {
        begin(r, now);
    }
}

void reserve_refresh(struct reservation *r, uint64_t now) {
    if (now < r->deadline) return;
    if (r->budget > 0) r->missed++;
    /* Periods follow each other, unless we are more than one behind. */
    begin(r, now - r->deadline < r->period ? r->deadline : now);
}

void reserve_charge(struct reservation *r, uint64_t used) {
    if (r->budget <= 0) return;                 /* it ran as an ordinary thread */
    r->budget -= (int64_t)used;
    if (r->budget <= 0) r->overran++;
}

uint64_t limit_wait(struct cpu_limit *l, uint64_t now, uint64_t window) {
    uint64_t quota = window * l->percent / 100;
    if (quota == 0) return 0;
    uint64_t passed = now > l->start ? (now - l->start) / window : 0;
    if (passed) {
        l->start += passed * window;
        /* Only this takes time off (its caller holds a lock); a CPU may add
           some meanwhile. */
        uint64_t used = __atomic_load_n(&l->used, __ATOMIC_RELAXED);
        uint64_t paid = used / quota < passed ? used : passed * quota;
        __atomic_sub_fetch(&l->used, paid, __ATOMIC_RELAXED);
    }
    uint64_t behind = __atomic_load_n(&l->used, __ATOMIC_RELAXED) / quota;
    if (behind == 0) return 0;
    uint64_t until = l->start + behind * window;
    return until > now ? until - now : 0;
}
