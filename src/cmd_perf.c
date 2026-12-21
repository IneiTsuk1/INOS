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
#include "print.h"
#include "heap.h"
#include "string.h"
#include "timer.h"
#include "vfs.h"
#include "bcache.h"
#include "ata.h"
#include "profile.h"
#include "ksyms.h"
#include "random.h"
#include "thread.h"
#include "cpu.h"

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

static uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

/* Time stamp counter ticks per millisecond, measured over 100 ms once. */
static uint64_t tsc_per_ms(void) {
    static uint64_t rate;
    if (rate == 0) {
        uint64_t start = start_clock(), tsc = rdtsc();
        while (now_ms() - start < 100) __asm__ volatile ("pause");
        rate = (rdtsc() - tsc) / 100;
        if (rate == 0) rate = 1;
    }
    return rate;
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
    uint64_t rate = tsc_per_ms();
    for (int i = 0; i < workers; i++) w[i] = (struct alloc_worker){ false, false, 12345u + (uint32_t)i };
    uint64_t start = rdtsc();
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
    uint64_t ns = (rdtsc() - start) * 1000000 / rate;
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
    uint64_t rate = tsc_per_ms();
    for (int pass = 1; pass <= 3; pass++) {
        uint64_t start = rdtsc();
        uint64_t bytes = read_programs(n);
        uint64_t us = (rdtsc() - start) * 1000 / rate;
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
    if (argc == 2 && strcmp(argv[1], "mem") == 0) mem = true;
    else if (argc == 2 && strcmp(argv[1], "disk") == 0) disk = true;
    else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    if (mem) bench_memory();
    if (disk) bench_disk();
}

static void cmd_cache(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "drop") == 0) {
        bcache_drop();
        kprintf("Block cache emptied.\n");
        return;
    }
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        bcache_enable(argv[1][1] == 'n');
        kprintf("Block cache %s.\n", argv[1]);
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    struct bcache_stats s;
    bcache_get_stats(&s);
    kprintf("Block cache %s: %lu of %lu blocks used (%lu KiB each)\n", s.enabled ? "on" : "off",
            s.used, s.capacity, (uint64_t)BCACHE_BLOCK_SIZE / 1024);
    kprintf("  %lu hits, %lu misses, %lu evictions, %lu sectors written through\n",
            s.hits, s.misses, s.evictions, s.writes);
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
    const char *p = argv[1];
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint64_t address = 0;
    for (; *p; p++) {
        int digit = *p >= '0' && *p <= '9' ? *p - '0'
                  : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10
                  : *p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;
        if (digit < 0) {
            shell_error("addr: %s is not a hex address\n", argv[1]);
            return;
        }
        address = address * 16 + (uint64_t)digit;
    }
    uint64_t offset;
    const char *name = ksyms_lookup(address, NULL, &offset);
    if (name == NULL) {
        shell_error("addr: %p is in no kernel function\n", (void *)address);
        return;
    }
    kprintf("%p is %s+0x%lx\n", (void *)address, name, offset);
}

/* dma [on|off]: show or switch bus master DMA for the disks. */
static void cmd_dma(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        bool on = argv[1][1] == 'n';
        if (!ata_set_dma(on)) shell_error("dma: this disk controller cannot do DMA\n");
        else kprintf("Disk transfers now use %s.\n", on ? "DMA" : "PIO");
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    struct ata_stats s;
    ata_get_stats(&s);
    kprintf("Disk transfers: %s\n", ata_dma() ? "DMA (the controller copies, IRQ 14 says when)"
                                             : "PIO (the CPU copies every word)");
    kprintf("  %lu sectors moved by DMA, %lu by PIO\n", s.dma_sectors, s.pio_sectors);
}

/* slabs [on|off]: list the slab caches, or switch them. */
static void cmd_slabs(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        slab_enable(argv[1][1] == 'n');
        kprintf("Slab caches %s.\n", argv[1]);
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    slab_list();
}

const struct command perf_commands[] = {
    { "bench", "bench [mem|disk|alloc|check]", "measure memory copies and disk reads",  NEEDS_NOTHING, cmd_bench },
    { "cache", "cache [drop|on|off]", "show, empty or switch the disk block cache", NEEDS_NOTHING, cmd_cache },
    { "slabs", "slabs [on|off]",   "list the kmalloc slab caches, or switch them", NEEDS_NOTHING, cmd_slabs },
    { "dma",   "dma [on|off]",     "show or switch DMA for disk transfers", NEEDS_DISK, cmd_dma },
    { "prof",  "prof start|stop|[TOP]", "profile the kernel: where the CPUs spend their time", NEEDS_NOTHING, cmd_prof },
    { "addr",  "addr ADDRESS",     "name the kernel function at a hex address", NEEDS_NOTHING, cmd_addr },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
