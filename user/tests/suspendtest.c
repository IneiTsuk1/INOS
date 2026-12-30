/* suspendtest [SECONDS [FILE]]: what a program sees of the machine's sleep
   (docs/power.md). It counts in 10 ms steps for so long, with a second thread
   that never stops, and says how often the clock jumped, also in FILE. The
   self-test puts the machine to sleep meanwhile. */
#include "libc.h"
#include "pthread.h"

static volatile bool done;
static volatile unsigned long turns;

static void *busy(void *arg) {
    while (!done) turns++;
    return arg;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 5, jumps = 0;
    pthread_t thread;
    if (pthread_create(&thread, NULL, busy, NULL) != 0) return 2;
    int64_t start = now_ms(), last = start, longest = 0;
    unsigned long before = 0, meanwhile = 0;
    while (now_ms() - start < seconds * 1000) {
        usleep(10000);
        int64_t now = now_ms();
        if (now - last > longest) longest = now - last;
        if (now - last > 900) {
            jumps++;
            meanwhile = turns - before;
        }
        last = now;
        before = turns;
    }
    done = true;
    pthread_join(thread, NULL);
    bool good = jumps == 1 && meanwhile < turns / 4;        /* the other thread stopped as well */
    FILE *f = argc > 2 ? fopen(argv[2], "w") : NULL;
    if (f) {
        fputs(good ? "slept once\n" : "wrong\n", f);
        fclose(f);
    }
    printf("suspendtest: stood still %d time%s, for %d ms at most; %lu turns meanwhile, %lu in all\n", jumps,
           jumps == 1 ? "" : "s", (int)longest, meanwhile, turns);
    return good ? 0 : 1;
}
