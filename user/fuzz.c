/* fuzz [SECONDS [SEED [FIRST LAST]]]: call system calls with random and awkward
   arguments, to find kernel bugs (item 72). The kernel must never crash,
   hang or leak memory, whatever a program passes it; a program may crash
   itself (a random munmap or sigreturn will), and that is fine.

   The calls are made by child processes running as the user nobody
   (65534), each in /tmp/fuzz with its standard files on /dev/null, so
   they cannot harm the disk or the console. Each child makes up to
   CALLS_PER_CHILD calls; one that blocks for too long (pause, a futex,
   a sleep of a year) is killed and a new one starts with the next seed.
   At the end the kernel's free memory is compared with before. */
#include "libc.h"
#include "sys/syscall.h"

#define CALLS_PER_CHILD 2000
#define CHILD_TIME_MS   300         /* longer than this: killed */
#define BUFFER_SIZE     65536
#define LEAK_LIMIT_KB   1024        /* more memory gone than this: a leak */

/* fuzz SECONDS SEED FIRST LAST: only calls FIRST to LAST, to find which
   one a failure comes from. */
static long only_first = 0, only_last = 255;

/* Calls left out: they would end the child before it fuzzes (exit),
   multiply it (fork), or replace it (execve). Everything else is fair. */
static bool skipped(long n) {
    return n == SYS_EXIT || n == SYS_THREAD_EXIT || n == SYS_FORK || n == SYS_EXECVE ||
           n < only_first || n > only_last;
}

static uint64_t state;

static uint64_t next(void) {                    /* xorshift64* */
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1Dull;
}

static uint8_t *buffer;
static const char *paths[] = {
    "/tmp/fuzz/a", "/tmp/fuzz/b", "/tmp/fuzz/dir", "/tmp/fuzz", "/tmp/fuzz/dir/x", "/",
    "/bin/true", "/etc/shadow", "/etc/passwd", "/proc/self", "/dev/null", "", ".", "..",
    "/tmp/fuzz/../../../etc", "/nonexistent/x", "/tmp/fuzz/link",
};

/* One argument: some kind of value a careless or hostile program might pass. */
static long argument(void) {
    uint64_t r = next();
    switch (r % 14) {
    case 0: return 0;
    case 1: return (long)(r >> 8) % 64;                         /* small numbers, flags, fds */
    case 2: return -1;
    case 3: return (long)next();                                /* anything */
    case 4: return (long)(buffer + (r >> 8) % BUFFER_SIZE);     /* inside a real buffer */
    case 5: return (long)(buffer + BUFFER_SIZE - (r >> 8) % 16);/* running off its end */
    case 6: return (long)(0xFFFFFFFF80000000ull + ((r >> 8) & 0x3FFFFFFF));   /* kernel code */
    case 7: return (long)(0xFFFF800000000000ull + ((r >> 8) & 0xFFFFFFFFFull)); /* kernel memory */
    case 8: return (long)(0x0000800000000000ull - ((r >> 8) % 8192));   /* the top of user space */
    case 9: return (long)(0x00007FFFFFFFF000ull);               /* the time page */
    case 10: return (long)paths[(r >> 8) % (sizeof(paths) / sizeof(paths[0]))];
    case 11: return (long)(4096ull << ((r >> 8) % 20));         /* sizes */
    case 12: return (long)(1ull << ((r >> 8) % 64));            /* single bits */
    default: return (long)((r >> 8) % 4096) - 2048;             /* small, either sign */
    }
}

/* The child: be nobody, then make the calls. */
static void fuzz_child(uint64_t seed) {
    int null = open("/dev/null", O_RDWR);
    if (null >= 0) {
        dup2(null, 0);
        dup2(null, 1);
        dup2(null, 2);
        if (null > 2) close(null);
    }
    if (chdir("/tmp/fuzz") != 0 || setgid(65534) != 0 || setuid(65534) != 0) _exit(100);
    state = seed ? seed : 1;
    buffer = malloc(BUFFER_SIZE);
    if (buffer == NULL) _exit(101);
    for (int i = 0; i < CALLS_PER_CHILD; i++) {
        if (i % 64 == 0) {                      /* fresh junk for calls that read structures */
            for (int j = 0; j < BUFFER_SIZE / 8; j++) ((uint64_t *)buffer)[j] = next();
        }
        long n;
        do n = (long)(next() % 256); while (skipped(n));
        long a[6];
        for (int j = 0; j < 6; j++) a[j] = argument();
        __syscall6(n, a[0], a[1], a[2], a[3], a[4], a[5]);
    }
    _exit(0);
}

/* Delete what the children made in `dir`: files in /tmp are memory,
   and must not count as lost. */
static void clean(const char *dir) {
    DIR *d = opendir(dir);
    if (d == NULL) return;
    struct dirent *e;
    char path[512];
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            clean(path);
            rmdir(path);
        } else {
            unlink(path);
        }
    }
    closedir(d);
}

/* MemFree plus the CPUs' page caches, from /proc/meminfo, in KiB. */
static long free_kb(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (f == NULL) return -1;
    char line[128];
    long total = 0, value;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemFree: %ld", &value) == 1 || sscanf(line, "PageCaches: %ld", &value) == 1) {
            total += value;
        }
    }
    fclose(f);
    return total;
}

/* Run children for `seconds`, from `seed` on. How many calls were made. */
static long run(int seconds, uint64_t *seed, int *crashed, int *killed) {
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    long calls = 0;
    do {
        pid_t pid = fork();
        if (pid < 0) {
            sleep(1);
            continue;
        }
        if (pid == 0) fuzz_child(*seed);
        int status = 0, waited = 0;
        while (waitpid(pid, &status, WNOHANG) == 0) {
            if (waited >= CHILD_TIME_MS) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                (*killed)++;
                break;
            }
            usleep(10000);
            waited += 10;
        }
        if (WIFSIGNALED(status) && WTERMSIG(status) != SIGKILL) (*crashed)++;
        calls += CALLS_PER_CHILD;               /* at most: a crash ends a child early */
        (*seed)++;
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - start.tv_sec < seconds);
    return calls;
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 10;
    uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 0;
    if (seed == 0) getrandom(&seed, sizeof(seed), 0);
    if (seconds < 1) seconds = 1;
    if (argc > 4) {
        only_first = atol(argv[3]);
        only_last = atol(argv[4]);
        if (only_first < 0 || only_last > 255 || only_first > only_last ||
            (only_first == only_last && skipped(only_first))) {
            fprintf(stderr, "fuzz: FIRST and LAST must name calls from 0 to 255\n");
            return 2;
        }
    }
    if (geteuid() != 0) {
        fprintf(stderr, "fuzz: run it as root (its children become nobody)\n");
        return 1;
    }
    uint64_t first = seed;
    mkdir("/tmp/fuzz", 0777);
    chmod("/tmp/fuzz", 0777);
    printf("fuzz: %d seconds of random system calls as nobody, seed %lu\n", seconds, (unsigned long)seed);

    /* A short round first: caches and tables the kernel fills once (and
       keeps) should not count as a leak. */
    int crashed = 0, killed = 0;
    run(1, &seed, &crashed, &killed);
    sleep(1);
    clean("/tmp/fuzz");
    long before = free_kb();
    long calls = run(seconds, &seed, &crashed, &killed);
    sleep(1);                                   /* let the reaper free the last children */
    clean("/tmp/fuzz");
    long after = free_kb();
    long lost = before - after;
    printf("fuzz: about %ld calls in %d seconds; %d children crashed themselves, %d were stuck and killed\n",
           calls, seconds, crashed, killed);
    printf("fuzz: free memory %ld KiB before, %ld KiB after (%+ld KiB)\n", before, after, -lost);
    bool ok = lost < LEAK_LIMIT_KB;
    printf("fuzz: %s (seed %lu repeats this run)\n", ok ? "the kernel survived, with no leak"
                                                      : "FAILED: memory was lost", (unsigned long)first);
    return ok ? 0 : 1;
}
