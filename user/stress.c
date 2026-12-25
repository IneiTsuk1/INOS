/* stress [SECONDS [SEED [KIND]]]: everything at once for a while (10 seconds):
   programs that start programs, talk through pipes, send signals, map and
   copy memory, count with threads and change files, on every CPU. Then all
   of it must be gone again: the same free memory as before, and no thread
   left. ipcstress and winstress load one part each; this is for what only
   goes wrong between the parts.

   Prints how much each kind did, and the seed, which gives the same choices
   again (not the same timing). KIND (0 to 5) does one kind alone, to find which
   one is at fault. Exit code 0: all is well. */
#include "libc.h"
#include "sys/mman.h"
#include "sys/sysinfo.h"

#define EACH          2             /* programs of each kind */
#define LEAK_LIMIT_KB 1024          /* more memory gone than this: a leak */
#define SETTLE_MS     3000          /* how long the last programs' memory may take to come back */
#define PAGE          4096

static uint64_t state;

static uint64_t next(void) {                    /* xorshift64* */
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1Dull;
}

static int below(int n) {
    return (int)((next() >> 33) % (uint64_t)n);
}

/* What waitpid says of `pid`, also when a signal comes in between. */
static int status_of(pid_t pid) {
    int status = -1;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    return status;
}

/* A child of a worker: with other random numbers than its parent. */
static pid_t start_child(void) {
    uint64_t seed = next();
    pid_t pid = fork();
    if (pid == 0) state = seed | 1;
    return pid;
}

/* ---- One round of each kind. False: something is wrong. ---------------------------- */

/* Start a program from the disk, and get its exit code. */
static bool programs(int me) {
    (void)me;
    int which = below(3);
    pid_t pid = start_child();
    if (pid < 0) return false;
    if (pid == 0) {
        if (which == 0) execl("/bin/true", "true", NULL);
        else if (which == 1) execl("/bin/false", "false", NULL);
        else execl("/bin/nosuch", "nosuch", NULL);
        _exit(44);
    }
    int status = status_of(pid);
    return WIFEXITED(status) && WEXITSTATUS(status) == (which == 0 ? 0 : which == 1 ? 1 : 44);
}

/* A child writes numbers in pieces of any size, and all of them arrive. */
static bool pipes(int me) {
    (void)me;
    int ends[2];
    uint32_t total = (uint32_t)below(200000), seen = 0;
    if (pipe(ends) < 0) return false;
    pid_t pid = start_child();
    if (pid < 0) return false;
    static uint8_t buffer[8192];
    if (pid == 0) {
        close(ends[0]);
        for (uint32_t sent = 0; sent < total; ) {
            uint32_t n = 1 + (uint32_t)below(sizeof(buffer));
            if (n > total - sent) n = total - sent;
            for (uint32_t i = 0; i < n; i++) buffer[i] = (uint8_t)((sent + i) * 31);
            if (write(ends[1], buffer, n) != (ssize_t)n) _exit(1);
            sent += n;
        }
        _exit(0);
    }
    close(ends[1]);
    bool right = true;
    ssize_t n;
    while ((n = read(ends[0], buffer, 1 + (size_t)below(sizeof(buffer)))) > 0) {
        for (ssize_t i = 0; i < n; i++) right &= buffer[i] == (uint8_t)((seen + (uint32_t)i) * 31);
        seen += (uint32_t)n;
    }
    close(ends[0]);
    return status_of(pid) == 0 && right && n == 0 && seen == total;
}

static volatile sig_atomic_t signals;
static void on_signal(int sig) {
    (void)sig;
    signals++;
}

/* Signals to a child that sleeps, works or waits; then one that ends it. */
static bool ended_by_signals(int me) {
    (void)me;
    pid_t pid = start_child();
    if (pid < 0) return false;
    if (pid == 0) {
        signal(SIGUSR1, on_signal);
        int kind = below(3);
        for (volatile uint64_t count = 0; ; count++) {
            if (kind == 0) usleep(1000);
            if (kind == 1) pause();
        }
    }
    usleep((unsigned)below(3000));              /* so that it catches some */
    int last = below(2) ? SIGKILL : SIGTERM;
    for (int i = below(20); i > 0; i--) {
        if (kill(pid, below(4) ? SIGCONT : SIGSTOP) < 0) return false;
    }
    if (kill(pid, last) < 0) return false;
    kill(pid, SIGCONT);                         /* if it was stopped: only then does SIGTERM end it */
    int status = status_of(pid);
    if (WIFSIGNALED(status) && WTERMSIG(status) == last) return true;
    printf("stress: signal %d ended it with status %x\n", last, (unsigned)status);
    return false;
}

/* Memory that is mapped, shared with a child by copy on write, cut into
   pieces and given back. */
static bool maps(int me) {
    (void)me;
    size_t pages = 4 + (size_t)below(300), hole = 1 + (size_t)below((int)pages - 3);
    uint8_t *p = mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return false;
    for (size_t i = 0; i < pages; i++) p[i * PAGE + i % PAGE] = (uint8_t)(i + 1);
    pid_t pid = start_child();
    if (pid < 0) return false;
    bool child = pid == 0, right = true;
    for (size_t i = 0; i < pages; i++) {        /* both write to the same pages, and see their own */
        right &= p[i * PAGE + i % PAGE] == (uint8_t)(i + 1);
        p[i * PAGE + i % PAGE] = child ? 0xCC : 0xAA;
    }
    if (mprotect(p, PAGE, PROT_READ) < 0 || munmap(p + hole * PAGE, PAGE) < 0) right = false;
    for (size_t i = 0; i < pages; i++) {
        if (i != hole) right &= p[i * PAGE + i % PAGE] == (child ? 0xCC : 0xAA);
    }
    if (child) _exit(right ? 0 : 1);            /* what is left goes with the program */
    if (munmap(p, hole * PAGE) < 0 || munmap(p + (hole + 1) * PAGE, (pages - hole - 1) * PAGE) < 0) right = false;
    return status_of(pid) == 0 && right;
}

static pthread_mutex_t counting = PTHREAD_MUTEX_INITIALIZER;
static long counted;

static void *count(void *arg) {
    for (long i = (long)arg; i > 0; i--) {
        pthread_mutex_lock(&counting);
        counted++;
        pthread_mutex_unlock(&counting);
        if (i % 64 == 0) free(malloc((size_t)i));
    }
    return arg;
}

/* Threads that all want one lock. */
static bool threads(int me) {
    (void)me;
    pthread_t ids[4];
    long want = 0;
    counted = 0;
    int started = 0;
    bool right = true;
    for (; started < 4; started++) {
        long rounds = 1 + below(500);
        if (pthread_create(&ids[started], NULL, count, (void *)rounds) != 0) {
            right = false;
            break;
        }
        want += rounds;
    }
    for (int i = 0; i < started; i++) right &= pthread_join(ids[i], NULL) == 0;
    return right && counted == want;
}

/* A file is written, moved, read back and removed. */
static bool files(int me) {
    static const char *const places[] = { "/tmp", "/tmp", "/home", "/fat" };
    const char *place = places[below(4)];
    char name[64], moved[64], text[64], back[64];
    snprintf(name, sizeof(name), "%s/stress%d.a", place, me);
    snprintf(moved, sizeof(moved), "%s/stress%d.b", place, me);
    int n = snprintf(text, sizeof(text), "%lx", (unsigned long)next());
    int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return errno == ENOENT;         /* a machine with no such disk */
    int copies = 1 + below(200);
    bool right = true;
    for (int i = 0; i < copies; i++) right &= write(fd, text, (size_t)n) == n;
    close(fd);
    right &= rename(name, moved) == 0 && access(name, F_OK) < 0;
    fd = open(moved, O_RDONLY);
    int i = 0;
    for (; read(fd, back, (size_t)n) == n; i++) right &= memcmp(text, back, (size_t)n) == 0;
    close(fd);
    return unlink(moved) == 0 && right && i == copies;
}

/* ---- All of them -------------------------------------------------------------------------- */

static const struct { const char *name; bool (*round)(int me); } kinds[] = {
    { "programs started", programs }, { "pipes filled and emptied", pipes },
    { "programs ended by signals", ended_by_signals }, { "memory maps copied on write", maps },
    { "groups of threads", threads }, { "files written, moved and removed", files },
};
#define KINDS ((int)(sizeof(kinds) / sizeof(kinds[0])))
static int only = -1;               /* one kind alone, to find which is at fault */

/* Run every kind until `ms` have gone by. False if anything was wrong. */
static bool run(uint64_t ms, bool tell) {
    long *rounds = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (rounds == MAP_FAILED) return false;
    uint64_t end = uptime() + ms;
    pid_t pids[KINDS * EACH];
    bool right = true;
    for (int i = 0; i < KINDS * EACH; i++) {
        int kind = only >= 0 ? only : i % KINDS;
        pids[i] = start_child();
        if (pids[i] == 0) {
            do {
                errno = 0;
                if (!kinds[kind].round(i)) {
                    printf("stress: FAILED %s, round %ld: %s\n", kinds[kind].name, rounds[i], strerror(errno));
                    _exit(1);
                }
                rounds[i]++;
            } while (uptime() < end);
            _exit(0);
        }
        right &= pids[i] > 0;
    }
    for (int i = 0; i < KINDS * EACH; i++) right &= pids[i] > 0 && status_of(pids[i]) == 0;
    for (int k = 0; k < KINDS && tell; k++) {
        long total = 0;
        for (int i = 0; i < KINDS * EACH; i++) total += (only >= 0 ? only : i % KINDS) == k ? rounds[i] : 0;
        if (only < 0 || only == k) printf("stress: %6ld %s\n", total, kinds[k].name);
    }
    munmap(rounds, PAGE);
    return right;
}

struct level { long free_kb; long threads; };

/* What the disk cache and the file systems' journals hold counts as free: they
   fill up, to a limit, while files are written, and that is no leak. */
static long disk_cache_kb(void) {
    char line[80];
    long kb = 0, journals = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f)) {
        sscanf(line, "DiskCache: %ld", &kb);
        sscanf(line, "Journals: %ld", &journals);
    }
    if (f) fclose(f);
    return kb + journals;
}

static struct level level(void) {
    long cache = disk_cache_kb();
    struct sysinfo info = { 0 };
    sysinfo(&info);
    return (struct level){ (long)(info.freeram * info.mem_unit / 1024) + cache, (long)info.procs };
}

int main(int argc, char **argv) {
    only = argc > 3 ? atoi(argv[3]) : -1;
    int seconds = argc > 1 ? atoi(argv[1]) : 10;
    uint64_t seed = argc > 2 ? strtoul(argv[2], NULL, 0) : uptime() * 2654435761u;
    if (seconds < 1) seconds = 1;
    if (only >= KINDS) only = -1;
    state = seed | 1;
    printf("stress: %d programs of %d kinds for %d seconds, seed %lu\n", KINDS * EACH, KINDS, seconds, (unsigned long)seed);
    setvbuf(stdout, NULL, _IOLBF, 0);

    /* A short round first: what the kernel fills once and keeps (caches,
       tables, slabs) is no leak. */
    bool right = run(1500, false);
    usleep(SETTLE_MS * 1000);
    struct level before = level();
    right = run((uint64_t)seconds * 1000, true) && right;
    struct level after = level();
    for (int waited = 0; waited < SETTLE_MS && (before.free_kb - after.free_kb >= LEAK_LIMIT_KB / 4 ||
                                                after.threads > before.threads); waited += 100) {
        usleep(100000);                         /* the idle threads free what has ended */
        after = level();
    }
    printf("stress: free memory and disk cache %ld KiB before, %ld KiB after; %ld threads before, %ld after\n",
           before.free_kb, after.free_kb, before.threads, after.threads);
    bool kept = before.free_kb - after.free_kb < LEAK_LIMIT_KB, ended = after.threads <= before.threads;
    if (!right) printf("stress: FAILED: a program was wrong (seed %lu)\n", (unsigned long)seed);
    if (!kept) printf("stress: FAILED: memory was lost (seed %lu)\n", (unsigned long)seed);
    if (!ended) printf("stress: FAILED: threads were left behind (seed %lu)\n", (unsigned long)seed);
    if (right && kept && ended) printf("stress: ok\n");
    return right && kept && ended ? 0 : 1;
}
