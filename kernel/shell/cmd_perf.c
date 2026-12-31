/* Performance measurements: the bench command.

   bench           measure memory copies and reading every program in /bin
   bench mem       only the memory part
   bench disk      only the disk part
   bench alloc     time kmalloc and kfree, with and without the slab caches
   bench check     check memset, memcpy and memmove give the right bytes

   Memory tests repeat until they have run for MIN_MS milliseconds of PIT
   ticks (100 Hz) and report the average. Disk passes are short, so they
   are timed with the CPU's time stamp counter, measured against the PIT. */
#include "shell.h"
#include "bcache.h"
#include "cpu.h"
#include "heap.h"
#include "ksyms.h"
#include "lock.h"
#include "memory.h"
#include "pmm.h"
#include "print.h"
#include "profile.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "timer.h"
#include "tsc.h"
#include "vfs.h"

#define MS_PER_TICK 10
#define MIN_MS      300
#define MEM_SIZE    (1024 * 1024)       /* bytes copied per round */
#define BUFFER_GAP  (5 * 4096 + 64)    /* between the two buffers: see bench_memory */
#define BIN_MAX     64                  /* programs read by the disk test */

static uint64_t now_ms(void) { return timer_ticks() * MS_PER_TICK; }

/* Wait for the next tick, so a test starts at the beginning of one. */
static uint64_t start_clock(void) {
    uint64_t t = timer_ticks();
    while (timer_ticks() == t) __asm__ volatile ("pause");
    return now_ms();
}

/* MiB per second for `rounds` rounds of MEM_SIZE bytes in `ms` ms. */
static uint64_t mib_per_s(uint64_t rounds, uint64_t ms) {
    return ms ? rounds * 1000 / ms : 0;
}

static void bench_memory(void) {
    /* One allocation, with b an odd number of pages after a. Exactly 1 MiB
       apart, a's and b's pages share slots in QEMU's direct-mapped software
       TLB, and under emulation every access then misses: memcpy looked 15
       times slower than it is. Real CPUs' TLBs are set-associative. */
    uint8_t *buffer = kmalloc(2 * MEM_SIZE + BUFFER_GAP + 64);
    if (buffer == NULL) {
        shell_error("bench: out of memory\n");
        return;
    }
    uint8_t *a = buffer, *b = buffer + MEM_SIZE + BUFFER_GAP;
    /* 64 spare bytes after each, for the unaligned and overlapping tests. */
    memset(a, 0x5A, MEM_SIZE + 64);
    memcpy(b, a, MEM_SIZE);                 /* warm up: touch every page first */

    uint64_t rounds = 0, start = start_clock();
    while (now_ms() - start < MIN_MS) { memcpy(b, a, MEM_SIZE); rounds++; }
    kprintf("  memcpy           %5lu MiB/s\n", mib_per_s(rounds, now_ms() - start));

    rounds = 0, start = start_clock();
    while (now_ms() - start < MIN_MS) { memcpy(b + 3, a + 1, MEM_SIZE); rounds++; }
    kprintf("  memcpy unaligned %5lu MiB/s\n", mib_per_s(rounds, now_ms() - start));

    rounds = 0, start = start_clock();
    while (now_ms() - start < MIN_MS) { memset(b, (int)rounds, MEM_SIZE); rounds++; }
    kprintf("  memset           %5lu MiB/s\n", mib_per_s(rounds, now_ms() - start));

    rounds = 0, start = start_clock();
    while (now_ms() - start < MIN_MS) { memmove(a + 64, a, MEM_SIZE); rounds++; }
    kprintf("  memmove overlap  %5lu MiB/s\n", mib_per_s(rounds, now_ms() - start));

    kfree(buffer);
}

/* Check memset, memcpy and memmove against byte-at-a-time copies, for
   every length up to 70 and every alignment up to 15, overlaps included.
   Returns false (and says where) on the first wrong byte. */
#define CHECK_SIZE 128

static bool check_memory(void) {
    static uint8_t buffer[CHECK_SIZE], expected[CHECK_SIZE];
    for (size_t length = 0; length <= 70; length++) {
        for (size_t from = 0; from < 16; from++) {
            for (size_t to = 0; to < 16; to++) {
                for (int op = 0; op < 3; op++) {
                    for (size_t i = 0; i < CHECK_SIZE; i++) buffer[i] = expected[i] = (uint8_t)(i * 7 + 1);
                    uint8_t *d = buffer + to + (op == 2 ? 0 : 40);    /* memmove overlaps */
                    uint8_t *e = expected + (d - buffer);
                    const uint8_t *s = buffer + from + (op == 2 ? 8 : 0);
                    const uint8_t *es = expected + (s - buffer);
                    if (op == 0) {
                        memset(d, 0xA5, length);
                        for (size_t i = 0; i < length; i++) e[i] = 0xA5;
                    } else if (op == 1) {
                        memcpy(d, s, length);
                        for (size_t i = 0; i < length; i++) e[i] = es[i];
                    } else {
                        memmove(d, s, length);
                        uint8_t copy[CHECK_SIZE];
                        for (size_t i = 0; i < length; i++) copy[i] = es[i];
                        for (size_t i = 0; i < length; i++) e[i] = copy[i];
                    }
                    for (size_t i = 0; i < CHECK_SIZE; i++) {
                        if (buffer[i] != expected[i]) {
                            static const char *const names[] = { "memset", "memcpy", "memmove" };
                            shell_error("bench: %s wrong at byte %lu (length %lu, from %lu, to %lu)\n",
                                        names[op], (uint64_t)i, (uint64_t)length,
                                        (uint64_t)from, (uint64_t)to);
                            return false;
                        }
                    }
                }
            }
        }
    }
    return true;
}

/* ---- bench alloc: kmalloc and kfree ----------------------------------------

   Each worker keeps LIVE objects alive (sizes 16 to 1024 bytes, picked
   by a cheap random number), and ALLOC_ROUNDS times frees one at random
   and allocates a new one in its place: the heap ends up fragmented, as a
   kernel's does. Run with 1 worker, then one per CPU at once. */

#define LIVE         256

#define ALLOC_ROUNDS 20000

struct alloc_worker {
    volatile bool done;
    bool failed;
    uint32_t seed;
};

static uint32_t next_random(uint32_t *seed) {
    *seed = *seed * 1103515245u + 12345u;      /* a simple LCG is enough here */
    return *seed >> 8;
}

static void alloc_work(void *arg) {
    struct alloc_worker *w = arg;
    void **live = kmalloc(LIVE * sizeof(void *));
    if (live == NULL) {
        w->failed = true;
        w->done = true;
        return;
    }
    for (int i = 0; i < LIVE; i++) live[i] = kmalloc(16 + next_random(&w->seed) % 1009);
    for (int round = 0; round < ALLOC_ROUNDS; round++) {
        int i = (int)(next_random(&w->seed) % LIVE);
        kfree(live[i]);
        live[i] = kmalloc(16 + next_random(&w->seed) % 1009);
        if (live[i] == NULL) w->failed = true;
    }
    for (int i = 0; i < LIVE; i++) kfree(live[i]);
    kfree(live);
    __atomic_store_n(&w->done, true, __ATOMIC_RELEASE);
}

/* Run `workers` threads at once; nanoseconds per kmalloc+kfree pair. */
static uint64_t alloc_run(int workers) {
    static struct alloc_worker w[MAX_CPUS];
    uint64_t rate = tsc_per_ms ? tsc_per_ms : 1;
    for (int i = 0; i < workers; i++) w[i] = (struct alloc_worker){ false, false, 12345u + (uint32_t)i };
    uint64_t start = tsc_now();
    for (int i = 0; i < workers; i++) {
        if (thread_create("allocbench", alloc_work, &w[i]) < 0) {
            w[i].failed = true;
            w[i].done = true;
        }
    }
    bool failed = false;
    for (int i = 0; i < workers; i++) {
        while (!__atomic_load_n(&w[i].done, __ATOMIC_ACQUIRE)) thread_sleep(1);
        failed |= w[i].failed;
    }
    uint64_t ns = (tsc_now() - start) * 1000000 / rate;
    if (failed) shell_error("bench: kmalloc failed\n");
    return ns / ((uint64_t)workers * ALLOC_ROUNDS);
}

static void bench_alloc(void) {
    bool was = slab_enabled();
    for (int on = 0; on <= 1; on++) {
        slab_enable(on);
        uint64_t one = alloc_run(1);
        uint64_t all = alloc_run(cpu_count);
        kprintf("  kmalloc+kfree, %s:  %5lu ns a pair on 1 CPU, %5lu ns a pair with %d CPUs at once\n",
                on ? "slab caches" : "heap only  ", one, all, cpu_count);
    }
    slab_enable(was);

    /* Big sizes: whole pages up to 4 KiB, vmalloc above. Every byte must
       be writable and keep its value, and every page must come back. */
    static const size_t sizes[] = { 1500, 4096, 4097, 20000, 300000 };
    void *big[sizeof(sizes) / sizeof(sizes[0])];
    /* Once first: vmalloc may add a page table, which stays. */
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) big[i] = kmalloc(sizes[i]);
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) kfree(big[i]);
    /* The stacks of threads that ended just before are given back by the idle
       threads meanwhile, and that changes the count too: try again. Memory
       lost here would be missing every time. */
    bool ok = true, all_back = false;
    uint64_t cycles = 0;
    for (int attempt = 0; attempt < 5 && ok && !all_back; attempt++) {
        if (attempt > 0) thread_sleep(20);
        uint64_t free_before = pmm_free_frames();
        uint64_t start = tsc_now();
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            big[i] = kmalloc(sizes[i]);
            if (big[i] == NULL) ok = false;
            else memset(big[i], (int)i + 1, sizes[i]);
        }
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            uint8_t *p = big[i];
            if (p && (p[0] != i + 1 || p[sizes[i] - 1] != i + 1)) ok = false;
            kfree(p);
        }
        cycles = (tsc_now() - start) / (sizeof(sizes) / sizeof(sizes[0]));
        /* The PMM's per-CPU caches may hold the pages; the count includes them. */
        all_back = pmm_free_frames() == free_before;
    }
    kprintf("  big kmalloc (1.5 KiB to 300 KiB) %lu cycles an alloc+free: %s\n", cycles,
            ok && all_back ? "pages and vmalloc, all memory back" : "WRONG");
}

struct names {
    char name[BIN_MAX][VFS_NAME_MAX];
    int count;
};

static bool add_name(const struct vfs_node *entry, void *context) {
    struct names *n = context;
    if (entry->is_directory || n->count == BIN_MAX) return true;
    memcpy(n->name[n->count++], entry->name, VFS_NAME_MAX);
    return true;
}

/* Read every program in /bin once. Returns the bytes read, or 0 on error. */
static uint64_t read_programs(const struct names *n) {
    uint64_t total = 0;
    char path[VFS_NAME_MAX + 8];
    for (int i = 0; i < n->count; i++) {
        memcpy(path, "/bin/", 5);
        memcpy(path + 5, n->name[i], strlen(n->name[i]) + 1);
        struct vfs_node file;
        if (!vfs_find(path, &file)) return 0;
        uint8_t *data = vfs_read_file(&file);
        if (data == NULL) return 0;
        total += file.size;
        kfree(data);
    }
    return total;
}

/* The page allocator, three ways: one page taken and given back at once;
   16384 taken then all given back; and churn while 16384 are held (give
   one back, take two, give one back), where an allocator that searches
   for free pages has the most to search. */
#define PAGE_BENCH_HELD 16384

static void bench_pages(void) {
    uint64_t *held = kmalloc(PAGE_BENCH_HELD * sizeof(uint64_t));
    if (held == NULL) {
        shell_error("bench: out of memory\n");
        return;
    }
    uint64_t rate = tsc_per_ms ? tsc_per_ms : 1;
    uint64_t start = tsc_now();
    for (int i = 0; i < 100000; i++) pmm_free_page(pmm_alloc_page());
    uint64_t pair = (tsc_now() - start) / 100000;

    start = tsc_now();
    int count = 0;
    while (count < PAGE_BENCH_HELD && (held[count] = pmm_alloc_page()) != 0) count++;
    uint64_t take = (tsc_now() - start) / (count ? count : 1);
    start = tsc_now();
    for (int i = 0; i < count; i++) pmm_free_page(held[i]);
    uint64_t give = (tsc_now() - start) / (count ? count : 1);

    count = 0;
    while (count < PAGE_BENCH_HELD && (held[count] = pmm_alloc_page()) != 0) count++;
    start = tsc_now();
    uint64_t seed = 12345;
    for (int round = 0; round < 20000 && count > 0; round++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        int i = (int)((seed >> 33) % (uint64_t)count);
        pmm_free_page(held[i]);
        held[i] = pmm_alloc_page();
        uint64_t extra = pmm_alloc_page();
        if (extra) pmm_free_page(extra);
    }
    uint64_t churn = (tsc_now() - start) / 20000;
    for (int i = 0; i < count; i++) if (held[i]) pmm_free_page(held[i]);
    kfree(held);
    kprintf("  page alloc+free         %5lu TSC cycles a pair\n", pair);
    kprintf("  take %d, give back    %5lu / %lu cycles a page\n", count, take, give);
    kprintf("  churn with %d held    %5lu cycles a round (free 1, take 2, free 1)\n", count, churn);
    (void)rate;

    /* Contiguous blocks of every order: aligned to their size, all their
       pages writable, and every page back afterwards. */
    uint64_t before = pmm_free_frames();
    uint64_t blocks[MAX_ORDER + 1];
    bool ok = true;
    start = tsc_now();
    for (int order = 0; order <= MAX_ORDER; order++) blocks[order] = pmm_alloc_pages(order);
    uint64_t contiguous = tsc_now() - start;
    for (int order = 0; order <= MAX_ORDER; order++) {
        uint64_t bytes = PAGE_SIZE << order;
        if (blocks[order] == 0 || blocks[order] % bytes != 0) {
            ok = false;
            continue;
        }
        memset(phys_to_virt(blocks[order]), order, bytes);
    }
    for (int order = 0; order <= MAX_ORDER; order++) {
        uint8_t *p = phys_to_virt(blocks[order]);
        if (blocks[order] && (p[0] != order || p[(PAGE_SIZE << order) - 1] != order)) ok = false;
        if (blocks[order]) pmm_free_pages(blocks[order], order);
    }
    ok = ok && pmm_free_frames() == before;
    kprintf("  blocks of 1 to %d pages %5lu cycles a block: %s\n", 1 << MAX_ORDER,
            contiguous / (MAX_ORDER + 1), ok ? "aligned, and every page came back" : "WRONG");

    /* Runs of any length and alignment: odd sizes (the tail goes back),
       and one bigger than the biggest buddy block (the carving path). */
    static const struct { uint64_t count, alignment; } runs[] = {
        { 3, 0 }, { 5, 65536 }, { 1000, 0 }, { 1, 1 << 20 }, { (1u << MAX_ORDER) + 300, 1 << 21 },
    };
    before = pmm_free_frames();
    ok = true;
    start = tsc_now();
    uint64_t got[sizeof(runs) / sizeof(runs[0])];
    for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
        got[i] = pmm_alloc_contiguous(runs[i].count, runs[i].alignment);
        uint64_t align = runs[i].alignment ? runs[i].alignment : PAGE_SIZE;
        if (got[i] == 0 || got[i] % align != 0) {
            ok = false;
            continue;
        }
        uint8_t *p = phys_to_virt(got[i]);
        memset(p, 0x5A, runs[i].count * PAGE_SIZE);
    }
    uint64_t runs_cycles = tsc_now() - start;
    if (pmm_free_frames() + 3 + 5 + 1000 + 1 + (1u << MAX_ORDER) + 300 != before) ok = false;
    for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
        if (got[i]) pmm_free_contiguous(got[i], runs[i].count);
    }
    ok = ok && pmm_free_frames() == before;
    kprintf("  runs of 3 to %u pages   %5lu cycles a run: %s\n", (1u << MAX_ORDER) + 300,
            runs_cycles / (sizeof(runs) / sizeof(runs[0])),
            ok ? "aligned, exact size, and every page came back" : "WRONG");
}

/* syscalls [reset]: how often programs made each system call, how often
   it failed, and what it cost on average (the dispatcher counts these). */
static void cmd_syscalls(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "reset") == 0) {
        syscall_reset_stats();
        kprintf("System call counts reset.\n");
        return;
    }
    if (argc == 3 && strcmp(argv[1], "irqs") == 0 &&
        (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
        syscall_set_irqs(argv[2][1] == 'n');
        kprintf("System calls now run with interrupts %s.\n", argv[2]);
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    static struct syscall_stat all[SYS_COUNT];  /* 6 KiB: not on the stack */
    syscall_get_stats(all);
    kprintf("number  call               calls    errors  cycles/call\n");
    uint64_t total = 0;
    for (int n = 0; n < SYS_COUNT; n++) {
        if (all[n].calls == 0) continue;
        const char *name = syscall_name(n);
        if (name == NULL) name = "(none)";
        char padded[17];                        /* kprintf has no %-16s */
        size_t length = strlen(name);
        if (length > 16) length = 16;
        memset(padded, ' ', 16);
        memcpy(padded, name, length);
        padded[16] = '\0';
        kprintf("%6d  %s %8lu  %8lu  %11lu\n", n, padded, all[n].calls,
                all[n].errors, all[n].tsc / all[n].calls);
        total += all[n].calls;
    }
    kprintf("%lu calls in all; they run with interrupts %s\n", total, syscall_irqs() ? "on" : "off");
}

static void bench_disk(void) {
    struct names *n = kmalloc(sizeof(*n));
    if (n == NULL) {
        shell_error("bench: out of memory\n");
        return;
    }
    n->count = 0;
    if (!vfs_list("/bin", add_name, n) || n->count == 0) {
        shell_error("bench: nothing to read in /bin\n");
        kfree(n);
        return;
    }
    bcache_drop();                              /* the first pass starts cold */
    struct bcache_stats before;
    bcache_get_stats(&before);
    uint64_t rate = tsc_per_ms ? tsc_per_ms : 1;
    for (int pass = 1; pass <= 3; pass++) {
        uint64_t start = tsc_now();
        uint64_t bytes = read_programs(n);
        uint64_t us = (tsc_now() - start) * 1000 / rate;
        if (bytes == 0) {
            shell_error("bench: could not read /bin\n");
            break;
        }
        kprintf("  read /bin pass %d  %lu programs, %lu KiB in %lu.%02lu ms%s\n", pass,
                (uint64_t)n->count, bytes / 1024, us / 1000, us % 1000 / 10,
                pass == 1 ? " (cold)" : "");
    }
    struct bcache_stats after;
    bcache_get_stats(&after);
    kprintf("  block cache      %lu hits, %lu misses\n",
            after.hits - before.hits, after.misses - before.misses);
    kfree(n);
}

static void cmd_bench(int argc, char **argv) {
    bool mem = argc == 1, disk = argc == 1;
    if (argc == 2 && strcmp(argv[1], "check") == 0) {
        if (check_memory()) kprintf("memset, memcpy and memmove are correct\n");
        return;
    }
    if (argc == 2 && strcmp(argv[1], "alloc") == 0) {
        bench_alloc();
        return;
    }
    if (argc == 2 && strcmp(argv[1], "pages") == 0) {
        bench_pages();
        return;
    }
    if (argc == 2 && strcmp(argv[1], "mem") == 0) mem = true;
    else if (argc == 2 && strcmp(argv[1], "disk") == 0) disk = true;
    else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    if (mem) bench_memory();
    if (disk) bench_disk();
}

/* prof start | stop | [TOP]: the sampling profiler (profile.c). To
   profile one command, put it between start and stop on one line:
   prof start; bench disk; prof stop; prof */
static void cmd_prof(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "start") == 0) {
        profile_start();
        kprintf("Profiling: every CPU samples %d times a second. prof stop ends it.\n",
                100 * PROFILE_SPEEDUP);
        return;
    }
    if (argc == 2 && strcmp(argv[1], "stop") == 0) {
        profile_stop();
        return;
    }
    int top = 15;
    if (argc == 2 && argv[1][0] >= '1' && argv[1][0] <= '9') {
        top = 0;
        for (const char *p = argv[1]; *p >= '0' && *p <= '9'; p++) top = top * 10 + (*p - '0');
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    profile_report(top);
}

/* addr ADDRESS: which kernel function an address is in. */
static void cmd_addr(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    uint64_t address;
    if (!shell_parse_address(argv[1], &address)) {
        shell_error("addr: %s is not a hex address\n", argv[1]);
        return;
    }
    uint64_t offset;
    const char *name = ksyms_lookup(address, NULL, &offset);
    if (name == NULL) {
        shell_error("addr: %p is in no kernel function\n", (void *)address);
        return;
    }
    kprintf("%p is %s+0x%lx\n", (void *)address, name, offset);
}

const struct command perf_commands[] = {
    { "bench", "bench [mem|disk|alloc|pages|check]", "measure memory copies, disk reads and allocators", NEEDS_NOTHING, cmd_bench },
    { "syscalls", "syscalls [reset|irqs on|irqs off]", "how often programs made each system call, and its cost", NEEDS_NOTHING, cmd_syscalls },
    { "prof",  "prof start|stop|[TOP]", "profile the kernel: where the CPUs spend their time", NEEDS_NOTHING, cmd_prof },
    { "addr",  "addr ADDRESS",     "name the kernel function at a hex address", NEEDS_NOTHING, cmd_addr },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
