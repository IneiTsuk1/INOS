/* threadtest: threads in a program (pthreads on thread_spawn, futex and
   thread_exit). Many threads count under one mutex; a condition hands
   work over; each thread has its own errno; exit, a crash or a kill in
   one thread ends them all. Prints what it checks; exits with the number
   of failures. */
#include "libc.h"

#define THREADS 4
#define ROUNDS  20000

static int failures;

static void check(bool ok, const char *what) {
    printf("  %-52s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

/* ---- A shared counter ---- */

static pthread_mutex_t counter_lock = PTHREAD_MUTEX_INITIALIZER;
static long counter;
static volatile int cpus_seen;

static void *count(void *arg) {
    for (int i = 0; i < ROUNDS; i++) {
        pthread_mutex_lock(&counter_lock);
        counter++;
        pthread_mutex_unlock(&counter_lock);
    }
    __atomic_or_fetch(&cpus_seen, 1 << (sched_getcpu() & 31), __ATOMIC_RELAXED);
    return (void *)((long)arg * 10);
}

/* ---- Ids and errno ---- */

static void *ids(void *arg) {
    int *out = arg;
    out[0] = getpid();
    out[1] = gettid();
    errno = 0;
    out[2] = close(1000) < 0 ? errno : 0;       /* EBADF, in this thread's errno */
    return NULL;
}

/* ---- A condition: a producer hands numbers to a consumer ---- */

static pthread_mutex_t box_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t box_changed = PTHREAD_COND_INITIALIZER;
static int box, box_full;

static void *producer(void *arg) {
    (void)arg;
    for (int i = 1; i <= 100; i++) {
        pthread_mutex_lock(&box_lock);
        while (box_full) pthread_cond_wait(&box_changed, &box_lock);
        box = i;
        box_full = 1;
        pthread_cond_broadcast(&box_changed);
        pthread_mutex_unlock(&box_lock);
    }
    return NULL;
}

/* ---- Memory that one thread maps and another uses ---- */

static void *map_some(void *arg) {
    (void)arg;
    char *p = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    for (int i = 0; i < 3 * 4096; i++) p[i] = (char)i;
    return p;
}

/* ---- Ending the program from a thread (each in a forked child) ---- */

static void *call_exit(void *arg) {
    (void)arg;
    usleep(20000);
    exit(42);
}

static void *crash(void *arg) {
    (void)arg;
    usleep(20000);
    *(volatile int *)16 = 1;
    return NULL;
}

static void *spin(void *arg) {
    (void)arg;
    for (;;) sched_yield();
    return NULL;
}

static volatile int never;

static void *sleep_on_futex(void *arg) {
    (void)arg;
    futex(&never, FUTEX_WAIT, 0, NULL);
    return NULL;
}

static int report_fd;

static void *late_writer(void *arg) {
    (void)arg;
    usleep(50000);
    write(report_fd, "y", 1);
    return NULL;
}

static void *fork_from_thread(void *arg) {
    (void)arg;
    pid_t pid = fork();
    if (pid == 0) _exit(7);                     /* the child has just this thread */
    int status = 0;
    waitpid(pid, &status, 0);
    return (void *)(long)WEXITSTATUS(status);
}

/* ---- Churn: map, copy and fork all at once, on several CPUs ---- */

static void *churn_map(void *arg) {
    (void)arg;
    for (int i = 0; i < 200; i++) {
        char *p = mmap(NULL, 8 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return (void *)1;
        for (int k = 0; k < 8; k++) p[k * 4096] = (char)k;
        if (munmap(p, 8 * 4096) != 0) return (void *)1;
    }
    return NULL;
}

static void *churn_copy(void *arg) {
    (void)arg;
    int fds[2];
    if (pipe(fds) != 0) return (void *)1;
    char out[512], in[512];
    for (int i = 0; i < 300; i++) {
        memset(out, (char)i, sizeof(out));
        if (write(fds[1], out, sizeof(out)) != (ssize_t)sizeof(out)) return (void *)1;
        if (read(fds[0], in, sizeof(in)) != (ssize_t)sizeof(in) || memcmp(in, out, sizeof(in))) {
            return (void *)1;
        }
    }
    close(fds[0]);
    close(fds[1]);
    return NULL;
}

static void *churn_fork(void *arg) {
    (void)arg;
    for (int i = 0; i < 20; i++) {
        pid_t pid = fork();
        if (pid == 0) _exit(counter == (long)THREADS * ROUNDS ? 0 : 1);   /* reads copied memory */
        int status = -1;
        if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) return (void *)1;
    }
    return NULL;
}

/* ---- All four at once ---- */

static bool run_all(pthread_t t[THREADS], void *(*fn)(void *)) {
    for (long i = 0; i < THREADS; i++) if (pthread_create(&t[i], NULL, fn, (void *)i) != 0) return false;
    return true;
}

static bool join_all(pthread_t t[THREADS]) {
    long bad = 0;
    for (int i = 0; i < THREADS; i++) {
        void *result = NULL;
        pthread_join(t[i], &result);
        bad += (long)result;
    }
    return bad == 0;
}

/* ---- The same pages, all at the same moment ---- */

#define RACE_PAGES 400

static char *race;
static volatile int arrived;

/* Each thread changes a byte of its own in every page, and all of them get to
   a page together: one of their faults maps (or copies) it, and the others
   find that done. */
static void *touch_same(void *arg) {
    long me = (long)arg, bad = 0;
    for (int i = 0; i < RACE_PAGES; i++) {
        __atomic_add_fetch(&arrived, 1, __ATOMIC_SEQ_CST);
        for (int spins = 0; arrived < (i + 1) * THREADS; spins++) if (spins > 1000) sched_yield();
        race[i * 4096 + me]++;
    }
    for (int i = 0; i < RACE_PAGES; i++) bad += race[i * 4096 + me] != race[me];
    return (void *)bad;
}

static bool race_right(int want) {
    for (int i = 0; i < RACE_PAGES * THREADS; i++) if (race[i / THREADS * 4096 + i % THREADS] != want) return false;
    return true;
}

static void test_same_page(void) {
    pthread_t t[THREADS];
    race = mmap(NULL, RACE_PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(race != MAP_FAILED && run_all(t, touch_same) && join_all(t) && race_right(1),
          "4 threads touch the same new pages at once");
    /* A child shares the pages now, so the next write to each copies it. */
    int hold[2], status = -1;
    char c;
    pipe(hold);
    pid_t pid = fork();
    if (pid == 0) {
        close(hold[1]);
        read(hold[0], &c, 1);
        _exit(race_right(1) ? 0 : 1);
    }
    arrived = 0;
    check(run_all(t, touch_same) && join_all(t) && race_right(2), "and write the same copy-on-write pages");
    close(hold[0]);
    close(hold[1]);
    waitpid(pid, &status, 0);
    check(status == 0, "the forked child still has the old ones");
    munmap(race, RACE_PAGES * 4096);
}

/* ---- Swap ("threadtest swap", once it is on) ---- */

#define SLICE_PAGES 512                         /* 2 MiB for each thread */

static uint64_t *slices;
static volatile int stop_checking;

static void fill_slice(uint64_t *p, uint64_t pages, uint64_t mark) {
    for (uint64_t i = 0; i < pages; i++) {
        p[i * 512] = i * 2654435761u + mark;
        p[i * 512 + 511] = ~(i + mark);
    }
}

static bool slice_right(const uint64_t *p, uint64_t pages, uint64_t mark) {
    for (uint64_t i = 0; i < pages; i++) {
        if (p[i * 512] != i * 2654435761u + mark || p[i * 512 + 511] != ~(i + mark)) return false;
    }
    return true;
}

/* Send its own slice out and read it back, while the others do that too. */
static void *page_out_and_in(void *arg) {
    long me = (long)arg;
    uint64_t *mine = slices + me * SLICE_PAGES * 512;
    for (uint64_t round = 0; round < 3; round++) {
        fill_slice(mine, SLICE_PAGES, round * 1000 + (uint64_t)me);
        if (madvise(mine, SLICE_PAGES * 4096, MADV_PAGEOUT) != 0) return (void *)1;
        if (!slice_right(mine, SLICE_PAGES, round * 1000 + (uint64_t)me)) return (void *)1;
    }
    return NULL;
}

/* Change its slice all the time, while another program takes the pages away. */
static void *keep_checking(void *arg) {
    long me = (long)arg;
    uint64_t *mine = slices + me * SLICE_PAGES * 512, mark = (uint64_t)me;
    while (!stop_checking) {
        if (!slice_right(mine, SLICE_PAGES, mark)) return (void *)1;
        fill_slice(mine, SLICE_PAGES, ++mark);
        sched_yield();
    }
    return slice_right(mine, SLICE_PAGES, mark) ? NULL : (void *)1;
}

/* Each touches its part of more memory than is free. */
static uint64_t part_pages;

static void *fill_part(void *arg) {
    long me = (long)arg;
    uint64_t *mine = slices + (uint64_t)me * part_pages * 512;
    fill_slice(mine, part_pages, (uint64_t)me);
    return slice_right(mine, part_pages, (uint64_t)me) ? NULL : (void *)1;
}

static uint64_t *map_pages(uint64_t pages) {
    return mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

/* The program with threads whose pages another one takes: its first thread
   waits in a system call, one sleeps on a futex, four use their memory. */
static int victim(int ready_fd, int stop_fd) {
    pthread_t t[THREADS], sleeper;
    uint64_t *cold = map_pages(1024);           /* 4 MiB that nobody looks at until the end */
    slices = map_pages(THREADS * SLICE_PAGES);
    if (cold == MAP_FAILED || slices == MAP_FAILED) return 2;
    /* All of it before the other program looks how much is free. */
    fill_slice(cold, 1024, 77);
    for (uint64_t i = 0; i < THREADS; i++) fill_slice(slices + i * SLICE_PAGES * 512, SLICE_PAGES, i);
    if (!run_all(t, keep_checking) || pthread_create(&sleeper, NULL, sleep_on_futex, NULL) != 0) return 2;
    char c = 'r';
    write(ready_fd, &c, 1);
    read(stop_fd, &c, 1);
    struct vm_stats st;
    vmstat(&st);
    stop_checking = 1;
    bool right = join_all(t) && slice_right(cold, 1024, 77);
    if (!right) return 3;
    return st.swapped_pages + st.swap_ins > 0 ? 0 : 4;
}

static int test_swap(void) {
    pthread_t t[THREADS];
    struct vm_stats st;
    printf("Swap and threads:\n");
    slices = map_pages(THREADS * SLICE_PAGES);
    check(run_all(t, page_out_and_in) && join_all(t), "4 threads send their pages to swap and back");
    vmstat(&st);
    check(st.swap_ins >= THREADS * SLICE_PAGES, "and they did go there");
    munmap(slices, THREADS * SLICE_PAGES * 4096ull);

    int ready[2], stop[2], code = -1, status = -1;
    char c;
    pipe(ready);
    pipe(stop);
    pid_t pid = fork();
    if (pid == 0) _exit(victim(ready[1], stop[0]));
    read(ready[0], &c, 1);
    int hungry = spawn_simple("mmaptest", "pressure");
    /* (4: all is right, but none of its own pages had to go: ours were enough.) */
    check(hungry > 0 && wait_code(hungry, &code) == hungry && (code == 0 || code == 4),
          "another program needs more than is free");
    write(stop[1], "s", 1);
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) != 4, "it got pages of a program with 6 threads");
    check(WIFEXITED(status) && WEXITSTATUS(status) != 3, "whose memory is right all the time");
    if (status != 0) check(false, "that program ended well");

    vmstat(&st);
    part_pages = (st.free_pages + 1536) / THREADS;      /* 6 MiB more than is free */
    slices = map_pages(part_pages * THREADS);
    check(slices != MAP_FAILED && run_all(t, fill_part) && join_all(t), "4 threads use 6 MiB more than is free");
    return failures;
}

/* Run fn in a child whose main thread waits forever: what ends it? */
static int child_status(void *(*fn)(void *), int threads) {
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t t;
        for (int i = 0; i < threads; i++) pthread_create(&t, NULL, fn, NULL);
        for (;;) pause();
    }
    int status = -1;
    waitpid(pid, &status, 0);
    return status;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "swap") == 0) return test_swap();
    printf("Threads:\n");
    pthread_t t[THREADS];
    bool made = true;
    for (long i = 0; i < THREADS; i++) made &= pthread_create(&t[i], NULL, count, (void *)i) == 0;
    long sum = 0;
    for (int i = 0; i < THREADS; i++) {
        void *result = NULL;
        pthread_join(t[i], &result);
        sum += (long)result;
    }
    check(made, "pthread_create makes 4 threads");
    check(counter == (long)THREADS * ROUNDS, "a mutex keeps 80000 increments whole");
    check(sum == 0 + 10 + 20 + 30, "pthread_join gives each thread's result");
    printf("  (they ran on %d CPU(s))\n", __builtin_popcount(cpus_seen));

    int got[3] = { 0 };
    errno = 0;
    pthread_t one;
    pthread_create(&one, NULL, ids, got);
    pthread_join(one, NULL);
    check(got[0] == getpid(), "a thread's getpid is the program's");
    check(got[1] != gettid() && got[1] > 0 && gettid() == getpid(),
          "gettid: its own id (the first thread's is the pid)");
    check(got[2] == EBADF && errno == 0, "each thread has its own errno");

    pthread_t p;
    pthread_create(&p, NULL, producer, NULL);
    int total = 0;
    for (int i = 1; i <= 100; i++) {
        pthread_mutex_lock(&box_lock);
        while (!box_full) pthread_cond_wait(&box_changed, &box_lock);
        total += box;
        box_full = 0;
        pthread_cond_broadcast(&box_changed);
        pthread_mutex_unlock(&box_lock);
    }
    pthread_join(p, NULL);
    check(total == 5050, "a condition hands over 100 numbers in order");

    struct timespec wait = { 0, 30000000 }, a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    long r = futex(&never, FUTEX_WAIT, 0, &wait);
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    check(r < 0 && errno == ETIMEDOUT && ms >= 25, "futex wait: ETIMEDOUT after its time");
    check(futex(&never, FUTEX_WAIT, 1, NULL) < 0 && errno == EAGAIN, "futex wait on a changed word: EAGAIN");

    pthread_t m;
    char *mapped = NULL;
    pthread_create(&m, NULL, map_some, NULL);
    pthread_join(m, (void **)&mapped);
    bool same = mapped != NULL;
    for (int i = 0; same && i < 3 * 4096; i++) same = mapped[i] == (char)i;
    check(same, "memory one thread maps, another reads");
    check(mapped && munmap(mapped, 3 * 4096) == 0, "and unmaps");

    pthread_t f;
    void *code = NULL;
    pthread_create(&f, NULL, fork_from_thread, NULL);
    pthread_join(f, &code);
    check((long)code == 7, "fork in a thread: the child runs, ends with 7");

    void *(*churners[3])(void *) = { churn_map, churn_copy, churn_fork };
    pthread_t churn[3];
    long bad = 0;
    for (int i = 0; i < 3; i++) pthread_create(&churn[i], NULL, churners[i], NULL);
    for (int i = 0; i < 3; i++) {
        void *result = NULL;
        pthread_join(churn[i], &result);
        bad += (long)result;
    }
    check(bad == 0, "mmap, pipes and fork at once in 3 threads");
    test_same_page();

    printf("Ending a program with threads:\n");
    int status = child_status(call_exit, 2);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 42, "exit(42) in a thread ends them all with 42");
    status = child_status(crash, 2);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "a crash in a thread: SIGSEGV ends them all");

    pid_t pid = fork();
    if (pid == 0) {
        pthread_t s;
        for (int i = 0; i < 3; i++) pthread_create(&s, NULL, spin, NULL);
        usleep(20000);
        return 3;                               /* main returns: the spinners end too */
    }
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 3, "main returns: threads still running end");

    pid = fork();
    if (pid == 0) {
        pthread_t s;
        for (int i = 0; i < 3; i++) pthread_create(&s, NULL, sleep_on_futex, NULL);
        for (;;) pause();
    }
    usleep(30000);
    kill(pid, SIGTERM);
    waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "kill: ends threads asleep on futexes");

    int fds[2];
    pipe(fds);
    pid = fork();
    if (pid == 0) {
        close(fds[0]);
        report_fd = fds[1];
        pthread_t s;
        pthread_create(&s, NULL, late_writer, NULL);
        pthread_exit(NULL);                     /* waits for the writer, then exits 0 */
    }
    close(fds[1]);
    waitpid(pid, &status, 0);
    char c = 0;
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0 && read(fds[0], &c, 1) == 1 && c == 'y',
          "pthread_exit in main: the others finish first");
    close(fds[0]);

    printf("threadtest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
