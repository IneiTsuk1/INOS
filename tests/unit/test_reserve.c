/* CPU time that is promised or limited (kernel/process/reserve.c), with clocks of our own. */
#include "unit.h"
#include "reserve.h"

TEST(reserve_share) {
    CHECK_INT(reserve_share(1, 4), 250000);
    CHECK_INT(reserve_share(1, 3), 333334);             /* rounded up: never promise too much */
    CHECK_INT(reserve_share(10000000000ull, 10000000000ull), RESERVE_WHOLE);
}

TEST(reserve_periods) {
    struct reservation r = { .runtime = 20, .period = 100 };
    reserve_wake(&r, 1000);                             /* the first begins at once */
    CHECK_INT(r.deadline, 1100);
    CHECK_INT(r.budget, 20);
    reserve_charge(&r, 15);
    reserve_refresh(&r, 1099);
    CHECK_INT(r.budget, 5);
    reserve_charge(&r, 7);                              /* 2 more than it had */
    CHECK(r.budget <= 0);
    CHECK_INT(r.overran, 1);
    reserve_charge(&r, 1000);                           /* as an ordinary thread: free */
    CHECK_INT(r.budget, -2);
    reserve_wake(&r, 1050);                             /* a sleep does not bring it back early */
    CHECK_INT(r.budget, -2);
    reserve_refresh(&r, 1100);
    CHECK_INT(r.budget, 20);
    CHECK_INT(r.deadline, 1200);
    CHECK_INT(r.missed, 0);
    reserve_refresh(&r, 1210);                          /* it never got the CPU */
    CHECK_INT(r.missed, 1);
    CHECK_INT(r.deadline, 1300);
    reserve_refresh(&r, 5000);                          /* far behind: from now on */
    CHECK_INT(r.deadline, 5100);
}

/* Waking late with a full budget must not take more than its share before the
   old deadline. */
TEST(reserve_wake_late) {
    struct reservation r = { .runtime = 20, .period = 100 };
    reserve_wake(&r, 1000);
    reserve_charge(&r, 10);
    reserve_wake(&r, 1020);                             /* 10 in the 80 left: under 20% */
    CHECK_INT(r.deadline, 1100);
    CHECK_INT(r.budget, 10);
    reserve_wake(&r, 1080);                             /* 10 in 20 would be half the CPU */
    CHECK_INT(r.deadline, 1180);
    CHECK_INT(r.budget, 20);
}

/* A program that always wants the CPU, counted in ticks of 10: it gets its
   percentage on average, also when that is less than a tick. */
TEST(limit_average) {
    static const uint32_t percents[] = { 1, 3, 25, 50, 99, 150 };
    for (int i = 0; i < 6; i++) {
        struct cpu_limit l = { .percent = percents[i], .start = 500 };
        uint64_t now = 500, ran = 0;
        int threads = percents[i] > 100 ? 2 : 1;
        while (now < 500 + 100000) {
            uint64_t wait = limit_wait(&l, now, 100);
            if (wait) {
                now += wait;
                continue;
            }
            now += 10;
            l.used += 10 * (uint64_t)threads;
            ran += 10 * (uint64_t)threads;
        }
        uint64_t want = 1000 * percents[i];
        CHECK(ran >= want - want / 20 - 20 && ran <= want + want / 20 + 20);
    }
}

TEST(limit_edges) {
    struct cpu_limit none = { .percent = 0, .used = 1000 };
    CHECK_INT(limit_wait(&none, 50, 100), 0);
    struct cpu_limit l = { .percent = 50, .start = 1000 };
    CHECK_INT(limit_wait(&l, 900, 100), 0);             /* another CPU's clock may be a little behind */
    l.used = 50;
    CHECK_INT(limit_wait(&l, 1060, 100), 40);
    CHECK_INT(limit_wait(&l, 1100, 100), 0);
    CHECK_INT(l.used, 0);
    CHECK_INT(limit_wait(&l, 900000, 100), 0);          /* idle for long: no credit */
    CHECK_INT(l.used, 0);
}
