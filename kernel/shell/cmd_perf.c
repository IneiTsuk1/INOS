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
#include "heapdebug.h"
#include "pmm.h"
#include "mmap.h"
#include "shm.h"
#include "memory.h"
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
#include "tsc.h"
#include "cpupower.h"
#include "syscall.h"
#include "refclock.h"
#include "lapic.h"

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

/* loader [lazy|eager]: read programs' pages as they are touched (lazy,
   the default), or all of them when they start (eager), to compare. */
static void cmd_loader(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "lazy") == 0 || strcmp(argv[1], "eager") == 0)) {
        vm_set_lazy_loading(argv[1][0] == 'l');
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    kprintf("Programs are loaded %s.\n", vm_lazy_loading()
            ? "lazily: each page is read from the file when first touched"
            : "eagerly: every page is read when the program starts");
}

/* hugepages [never|madvise|always]: when programs' anonymous memory may
   use 2 MiB pages (madvise: only where they ask, the default). */
static void cmd_hugepages(int argc, char **argv) {
    static const char *names[] = { "never", "madvise", "always" };
    if (argc == 2) {
        int mode = -1;
        for (int i = 0; i < 3; i++) if (strcmp(argv[1], names[i]) == 0) mode = i;
        if (mode < 0) {
            shell_usage(argv[0]);
            return;
        }
        vm_set_huge_mode((enum huge_mode)mode);
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    static const char *what[] = {
        "never: programs get 4 KiB pages only",
        "madvise: 2 MiB pages where a program asks (MAP_HUGETLB, MADV_HUGEPAGE)",
        "always: 2 MiB pages wherever a whole 2 MiB of anonymous memory is touched",
    };
    kprintf("Huge pages: %s\n", what[vm_huge_mode()]);
}

/* clocks test, on one CPU (this thread is pinned there): sleeps must end
   after their time, and soon after. Measured with the reference clock, not
   the TSC the timer itself goes by. A moment already past when the timer is
   armed counts too: 1 ns. And the time-slice ticks must come at 100 Hz. */
#define TEST_ROUNDS 20
#define TEST_LATE_US 2000       /* the best round of each length: well under a 10 ms tick */
static bool clocks_test_cpu(int cpu) {
    static const uint32_t sleep_us[] = { 0, 200, 1000, 3000, 12000 };
    uint64_t hz = refclock_hz();
    bool ok = cpu_current()->index == cpu;
    uint64_t early = 0, worst = 0, best_worst = 0;
    for (size_t i = 0; i < sizeof(sleep_us) / sizeof(sleep_us[0]); i++) {
        uint64_t best = ~0ull;
        for (int round = 0; round < TEST_ROUNDS; round++) {
            uint64_t start = refclock_read();
            thread_sleep_ns(sleep_us[i] ? sleep_us[i] * 1000ull : 1);
            uint64_t took = (refclock_read() - start) * 1000000 / hz;
            /* The TSC's rate is only measured: allow it 0.1 % and 2 us. */
            if (took + took / 1000 + 2 < sleep_us[i]) early++;
            uint64_t late = took > sleep_us[i] ? took - sleep_us[i] : 0;
            if (late < best) best = late;
            if (late > worst) worst = late;
        }
        if (best > best_worst) best_worst = best;
    }
    struct cpu *c = cpu_current();
    uint64_t ticks = 0;
    /* A busy host can take the CPU away from a virtual machine: try again. */
    for (int i = 0; i < 5 && (ticks < 18 || ticks > 22); i++) {
        uint64_t before = c->timer_ticks, start = refclock_read();
        while (refclock_read() - start < hz / 5) __asm__ volatile ("pause");    /* 200 ms */
        ticks = c->timer_ticks - before;
    }
    ok = ok && early == 0 && best_worst <= TEST_LATE_US && ticks >= 18 && ticks <= 22;
    kprintf("CPU %d: %s: %lu sleeps ended early, late by %lu us at best and %lu us at worst; "
            "%lu ticks in 200 ms\n", cpu, ok ? "ok" : "WRONG", early, best_worst, worst, ticks);
    return ok;
}

/* clocks [test]: the reference clocks found, and the rates measured with
   them; or check every CPU's timer against the reference. */
static void cmd_clocks(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "test") == 0) {
        if (refclock_name() == NULL) {
            shell_error("clocks: no HPET or ACPI PM timer to test against\n");
            return;
        }
        int id = thread_current()->id;
        uint64_t before = thread_get_affinity(id), online = cpus_online_mask();
        bool ok = true;
        lapic_timer_list();
        for (int cpu = 0; cpu < cpu_count; cpu++) {
            if (!(online & (1ull << cpu))) continue;
            if (thread_set_affinity(id, 1ull << cpu) == 0) ok = clocks_test_cpu(cpu) && ok;
            else ok = false;
        }
        thread_set_affinity(id, before);
        if (ok) kprintf("Every timer is right.\n");
        else shell_error("clocks: a timer is wrong\n");
        return;
    }
    if (argc != 1) {
        shell_usage("clocks");
        return;
    }
    refclock_list();
    lapic_timer_list();
}

/* idle [hlt|mwait]: how idle CPUs wait (mwait only if the CPU has it). */
static void cmd_idle(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "hlt") == 0 || strcmp(argv[1], "mwait") == 0)) {
        if (!idle_set_mwait(argv[1][0] == 'm')) {
            shell_error("idle: this CPU has no MONITOR/MWAIT\n");
            return;
        }
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    kprintf("Idle CPUs wait with %s%s.\n", idle_mwait() ? "mwait" : "hlt",
            idle_have_mwait() ? "" : " (the CPU has no MONITOR/MWAIT)");
}

/* cpupower [performance|balanced|powersave|test]: how fast the CPUs run. */
static void cmd_cpupower(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "test") == 0) {
        if (!cpupower_test_registers()) shell_error("cpupower: that register had something in it\n");
        return;
    }
    if (argc == 2) {
        enum cpupower_mode mode = 0;
        while (mode < CPUPOWER_MODES && strcmp(argv[1], cpupower_mode_name(mode)) != 0) mode++;
        if (mode == CPUPOWER_MODES) shell_usage(argv[0]);
        else if (!cpupower_set_mode(mode)) shell_error("cpupower: the speed cannot be set here (cpupower says why)\n");
        return;
    }
    if (argc != 1) shell_usage(argv[0]);
    else cpupower_show();
}

/* shm: the shared memory objects, and files mapped MAP_SHARED. */
static void cmd_shm(int argc, char **argv) {
    (void)argc; (void)argv;
    shm_list();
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
    if (argc == 3 && strcmp(argv[1], "writeback") == 0 &&
        (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
        bool on = argv[2][1] == 'n';
        if (!bcache_set_write_back(on)) shell_error("cache: some changed blocks could not be written\n");
        kprintf("Writes now go %s.\n", on ? "to the cache, and to the disk within 2 seconds"
                                          : "to the disk at once (write-through)");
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
    kprintf("  %lu hits, %lu misses, %lu evictions, %lu blocks read ahead\n",
            s.hits, s.misses, s.evictions, s.read_ahead);
    kprintf("  writes: %s, %lu blocks waiting, %lu written back, %lu sectors written\n",
            s.write_back ? "write-back" : "write-through", s.dirty, s.written_back, s.writes);
    kprintf("  %lu pages shown by shared mappings of files\n", s.mapped);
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

/* A hex address, with or without 0x. False if `text` is not one. */
static bool parse_address(const char *text, uint64_t *out) {
    const char *p = text;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint64_t address = 0;
    for (; *p; p++) {
        int digit = *p >= '0' && *p <= '9' ? *p - '0'
                  : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10
                  : *p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;
        if (digit < 0) return false;
        address = address * 16 + (uint64_t)digit;
    }
    *out = address;
    return true;
}

/* addr ADDRESS: which kernel function an address is in. */
static void cmd_addr(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    uint64_t address;
    if (!parse_address(argv[1], &address)) {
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
    if (argc == 2 && strcmp(argv[1], "flush") == 0) {
        slab_flush();
        kprintf("Every CPU's spare objects went back; empty pages went back to the PMM.\n");
        return;
    }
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

/* ---- heap: errors, and who has the memory ----------------------------------- */

#define HEAP_SITES 256

/* `heap mark` notes the number the next allocation gets: `heap leaks` lists
   those from then on that are still there. */
static uint64_t heap_mark;

static void heap_show(void) {
    kprintf("Heap errors found: %lu\n", heap_error_count());
    kprintf("First-fit heap: %lu requests since boot%s\n", heap_alloc_count(),
            slab_enabled() ? " (the slab caches and vmalloc serve kmalloc)" : "");
    if (!heapdebug_on) {
        kprintf("Debug mode: off (boot with heapdebug on the kernel's command line)\n");
        return;
    }
    struct heapdebug_stats s;
    heapdebug_get_stats(&s);
    kprintf("Debug mode: on, %lu KiB of records\n", s.record_pages * 4);
    kprintf("  In use:     %lu allocations, %lu KiB (at most %lu KiB)\n", s.live,
            s.live_bytes / 1024, s.peak_bytes / 1024);
    kprintf("  Since boot: %lu allocations\n", s.made);
    kprintf("  Quarantine: %lu freed objects, %lu KiB\n", s.quarantined, s.quarantined_bytes / 1024);
}

/* Who made the allocations from number `since` on that are still there. */
static void heap_show_sites(uint64_t since, int most) {
    /* Not from kmalloc: it would be in its own list. */
    static struct heap_site sites[HEAP_SITES];
    static struct mutex sites_mutex;
    mutex_lock(&sites_mutex);
    int n = heapdebug_sites(since, sites, HEAP_SITES);
    kprintf("   count       bytes  oldest  allocated by\n");
    for (int i = 0; i < n && i < most; i++) {
        uint64_t offset;
        const char *name = ksyms_lookup(sites[i].caller - 1, NULL, &offset);
        kprintf("  %6lu  %10lu  %5lus  %s+0x%lx\n", sites[i].count, sites[i].bytes,
                (timer_ticks() - sites[i].oldest_tick) / 100, name ? name : "?",
                name ? offset + 1 : sites[i].caller);
    }
    if (n > most) kprintf("  ... and %d more places\n", n - most);
    mutex_unlock(&sites_mutex);
}

static void cmd_heap(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "";
    int most = 20;
    uint64_t address;
    if (argc == 1) {
        heap_show();
    } else if (argc == 2 && strcmp(what, "check") == 0) {
        uint64_t errors = heap_check();
        if (errors) shell_error("heap: %lu new errors\n", errors);
        else kprintf("The heap is whole%s.\n", heapdebug_on ? ", canaries and quarantine too" : "");
    } else if (argc == 2 && strcmp(what, "test") == 0) {
        if (!heap_selftest()) shell_error("heap: a mistake was not found\n");
    } else if (strcmp(what, "top") != 0 && strcmp(what, "mark") != 0 &&
               strcmp(what, "leaks") != 0 && strcmp(what, "info") != 0) {
        shell_usage(argv[0]);
    } else if (!heapdebug_on) {
        shell_error("heap: %s needs the debug mode: boot with heapdebug\n", what);
    } else if (strcmp(what, "top") == 0 && (argc == 2 ||
               (argc == 3 && shell_parse_int(argv[2], &most) && most > 0))) {
        heap_show_sites(0, most);
    } else if (argc == 2 && strcmp(what, "mark") == 0) {
        struct heapdebug_stats s;
        heapdebug_get_stats(&s);
        heap_mark = s.made;
        kprintf("Marked. heap leaks shows what is allocated from now on and not freed.\n");
    } else if (argc == 2 && strcmp(what, "leaks") == 0) {
        heap_show_sites(heap_mark, HEAP_SITES);
    } else if (argc == 3 && strcmp(what, "info") == 0 && parse_address(argv[2], &address)) {
        if (!heapdebug_describe(address)) shell_error("heap: nothing is known of %p\n", (void *)address);
    } else {
        shell_usage(argv[0]);
    }
}

/* ---- top, nice, killall ---------------------------------------------------- */

#define TOP_MAX 64

/* Parse a whole number, maybe negative. False if it is not one. */
bool shell_parse_int(const char *text, int *out) {
    bool negative = *text == '-';
    if (negative || *text == '+') text++;
    if (*text == '\0') return false;
    int value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || value > 100000) return false;
        value = value * 10 + (*text - '0');
    }
    *out = negative ? -value : value;
    return true;
}

/* top [SECONDS]: measure for a while (1 second unless told), then list
   every thread by how much CPU it used in that time, busiest first. 100%
   is one whole CPU. CPU time comes from the TSC at every thread switch,
   so it is exact, not a count of timer ticks. */
static void cmd_top(int argc, char **argv) {
    int seconds = 1;
    if (argc > 2 || (argc == 2 && (!shell_parse_int(argv[1], &seconds) || seconds < 1 || seconds > 60))) {
        shell_usage(argv[0]);
        return;
    }
    static struct thread_info before[TOP_MAX], after[TOP_MAX];
    static uint64_t used[TOP_MAX];
    uint64_t idle_before[MAX_CPUS];
    int n_before = thread_snapshot(before, TOP_MAX);
    for (int c = 0; c < cpu_count; c++) idle_before[c] = cpu_idle_tsc(c);
    uint64_t start = tsc_now();
    thread_sleep((uint64_t)seconds * 1000);
    int n = thread_snapshot(after, TOP_MAX);
    uint64_t window = tsc_now() - start;
    if (window == 0) window = 1;

    kprintf("CPU use over %d s (100%% = one CPU):", seconds);
    for (int c = 0; c < cpu_count; c++) {
        uint64_t idle = cpu_idle_tsc(c) - idle_before[c];
        kprintf("  CPU %d %3lu%%", c, idle < window ? 100 - idle * 100 / window : 0);
    }
    kprintf("\n");

    for (int i = 0; i < n; i++) {
        used[i] = after[i].run_tsc;
        for (int j = 0; j < n_before; j++) {
            if (before[j].id == after[i].id) {
                used[i] -= before[j].run_tsc;
                break;
            }
        }
    }
    /* Busiest first: a selection sort of at most TOP_MAX lines. */
    static const char *const states[] = { "ready", "running", "sleeping", "blocked", "dead", "new" };
    kprintf("   ID    CPU  STATE     NICE   TOTAL ms  NAME\n");
    for (int shown = 0; shown < n; shown++) {
        int pick = -1;
        for (int i = 0; i < n; i++) {
            if (used[i] != (uint64_t)-1 && (pick < 0 || used[i] > used[pick])) pick = i;
        }
        struct thread_info *t = &after[pick];
        uint64_t tenths = used[pick] * 1000 / window;
        const char *state = states[t->state];
        kprintf("  %3d  %3lu.%lu%%  %s", t->id, tenths / 10, tenths % 10, state);
        for (size_t pad = strlen(state); pad < 8; pad++) kprintf(" ");     /* no %-8s */
        kprintf("  %4d  %9lu  %s\n", t->nice, tsc_to_us(t->run_tsc) / 1000, t->name);
        used[pick] = (uint64_t)-1;
    }
}

int shell_for_threads(const char *who, bool (*fn)(int id, int arg), int arg) {
    static struct thread_info list[TOP_MAX];
    int number;
    bool by_id = shell_parse_int(who, &number);
    int n = thread_snapshot(list, TOP_MAX), done = 0;
    for (int i = 0; i < n; i++) {
        if (by_id ? list[i].id == number : strcmp(list[i].name, who) == 0) {
            if (fn(list[i].id, arg)) done++;
        }
    }
    return done;
}

/* nice VALUE ID|NAME: from -10 (runs first) to 10 (runs last); 0 is normal. */
static void cmd_nice(int argc, char **argv) {
    int value;
    if (argc != 3 || !shell_parse_int(argv[1], &value) || value < -10 || value > 10) {
        shell_usage(argv[0]);
        return;
    }
    int n = shell_for_threads(argv[2], thread_set_nice, value);
    if (n == 0) shell_error("nice: no thread %s\n", argv[2]);
    else kprintf("%d thread%s now at nice %d\n", n, n == 1 ? "" : "s", value);
}

/* Parse a CPU list such as "1", "0,2" or "0-2" into a mask. */
static bool parse_cpu_list(const char *text, uint64_t *mask) {
    *mask = 0;
    const char *p = text;
    while (*p) {
        int first = 0, last;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') first = first * 10 + (*p++ - '0');
        last = first;
        if (*p == '-') {
            p++;
            if (*p < '0' || *p > '9') return false;
            last = 0;
            while (*p >= '0' && *p <= '9') last = last * 10 + (*p++ - '0');
        }
        if (first > last || last >= MAX_CPUS) return false;
        for (int c = first; c <= last; c++) *mask |= (uint64_t)1 << c;
        if (*p == ',') p++;
        else if (*p) return false;
    }
    return *mask != 0;
}

static void print_cpu_list(uint64_t mask) {
    bool any = false;
    for (int c = 0; c < MAX_CPUS; c++) {
        if (!((mask >> c) & 1)) continue;
        int last = c;
        while (last + 1 < MAX_CPUS && ((mask >> (last + 1)) & 1)) last++;
        kprintf(any ? ",%d" : "%d", c);
        if (last > c) kprintf("-%d", last);
        any = true;
        c = last;
    }
}

static bool show_affinity(int id, int arg) {
    (void)arg;
    uint64_t mask = thread_get_affinity(id);
    if (mask == 0) return false;
    kprintf("  thread %d may run on CPU%s ", id, (mask & (mask - 1)) ? "s" : "");
    print_cpu_list(mask);
    kprintf("\n");
    return true;
}

static bool set_affinity(int id, int arg) {
    return thread_set_affinity(id, (uint64_t)(uint32_t)arg) == 0;
}

/* taskset ID|NAME: which CPUs a thread may run on.
   taskset CPUS ID|NAME: pin it to CPUS ("1", "0,2", "0-1"). */
static void cmd_taskset(int argc, char **argv) {
    if (argc == 2) {
        if (shell_for_threads(argv[1], show_affinity, 0) == 0) shell_error("taskset: no thread %s\n", argv[1]);
        return;
    }
    uint64_t mask;
    if (argc != 3 || !parse_cpu_list(argv[1], &mask)) {
        shell_usage(argv[0]);
        return;
    }
    if ((mask & cpus_online_mask()) == 0) {
        shell_error("taskset: none of CPUs %s is running\n", argv[1]);
        return;
    }
    int n = shell_for_threads(argv[2], set_affinity, (int)(uint32_t)mask);
    if (n == 0) shell_error("taskset: no thread %s\n", argv[2]);
    else shell_for_threads(argv[2], show_affinity, 0);
}

/* balance [on|off]: the thread balancer, which evens out busy CPUs. */
static void cmd_balance(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        thread_balance_set(argv[1][1] == 'n');
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    uint64_t moved = 0;
    for (int c = 0; c < cpu_count; c++) moved += cpus[c].moved_in;
    kprintf("The thread balancer is %s. Threads moved between CPUs so far: %lu", thread_balance_on() ? "on" : "off", moved);
    kprintf(" (stolen by idle CPUs: ");
    uint64_t stolen = 0;
    for (int c = 0; c < cpu_count; c++) stolen += cpus[c].steals;
    kprintf("%lu)\n", stolen);
}

/* pstree: programs by parent. A program whose parent is the kernel's
   shell (or has ended) is a root; kernel threads are listed after. */
static struct thread_info tree[TOP_MAX];
static int tree_count;

static bool alive(int id) {
    for (int i = 0; i < tree_count; i++) {
        if (tree[i].id == id) return true;
    }
    return false;
}

static void print_branch(int at, int depth) {
    kprintf("  ");
    for (int d = 0; d < depth; d++) kprintf(d == depth - 1 ? "`- " : "   ");
    kprintf("%s (%d", tree[at].name, tree[at].id);
    if (tree[at].group != tree[at].id) kprintf(", group %d", tree[at].group);
    kprintf(")\n");
    if (depth >= 16) return;                    /* deep enough to read */
    for (int i = 0; i < tree_count; i++) {
        if (tree[i].program && tree[i].parent == tree[at].id) print_branch(i, depth + 1);
    }
}

static void cmd_pstree(int argc, char **argv) {
    (void)argv;
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    tree_count = thread_snapshot(tree, TOP_MAX);
    kprintf("Programs:\n");
    int programs = 0;
    for (int i = 0; i < tree_count; i++) {
        if (!tree[i].program) continue;
        programs++;
        if (tree[i].parent == 0 || !alive(tree[i].parent)) print_branch(i, 0);
    }
    if (programs == 0) kprintf("  (none)\n");
    kprintf("Kernel threads:");
    for (int i = 0; i < tree_count; i++) {
        if (!tree[i].program) kprintf(" %s(%d)", tree[i].name, tree[i].id);
    }
    kprintf("\n");
}

static bool kill_one(int id, int arg) {
    (void)arg;
    return thread_kill(id);
}

/* killall NAME: stop every program called NAME. */
static void cmd_killall(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    int n = shell_for_threads(argv[1], kill_one, 0);
    if (n == 0) shell_error("killall: no program called %s\n", argv[1]);
    else kprintf("Stopped %d thread%s\n", n, n == 1 ? "" : "s");
}

const struct command perf_commands[] = {
    { "bench", "bench [mem|disk|alloc|pages|check]", "measure memory copies, disk reads and allocators", NEEDS_NOTHING, cmd_bench },
    { "cpupower", "cpupower [performance|balanced|powersave|test]", "how fast the CPUs run", NEEDS_NOTHING, cmd_cpupower },
    { "idle",   "idle [hlt|mwait]",  "how idle CPUs wait", NEEDS_NOTHING, cmd_idle },
    { "clocks", "clocks [test]",     "the HPET and ACPI PM timer, and the TSC and APIC timer rates measured with them; or test every CPU's timer", NEEDS_NOTHING, cmd_clocks },
    { "shm",    "shm",               "list shared memory objects and shared file mappings", NEEDS_NOTHING, cmd_shm },
    { "hugepages", "hugepages [never|madvise|always]", "when programs get 2 MiB pages", NEEDS_NOTHING, cmd_hugepages },
    { "loader", "loader [lazy|eager]", "load programs page by page as they run, or all at once", NEEDS_NOTHING, cmd_loader },
    { "syscalls", "syscalls [reset|irqs on|irqs off]", "how often programs made each system call, and its cost", NEEDS_NOTHING, cmd_syscalls },
    { "cache", "cache [drop|on|off|writeback on|off]", "show, empty or switch the disk block cache", NEEDS_NOTHING, cmd_cache },
    { "top",   "top [SECONDS]",    "which threads used the CPUs, over 1 second or SECONDS", NEEDS_NOTHING, cmd_top },
    { "nice",  "nice VALUE ID|NAME", "set a thread's priority: -10 first, 0 normal, 10 last", NEEDS_NOTHING, cmd_nice },
    { "pstree", "pstree",            "programs as a tree, by who started whom", NEEDS_NOTHING, cmd_pstree },
    { "killall", "killall NAME",   "stop every program called NAME",       NEEDS_NOTHING, cmd_killall },
    { "taskset", "taskset [CPUS] ID|NAME", "show or set which CPUs a thread may run on (CPUS: 1, 0,2 or 0-1)", NEEDS_NOTHING, cmd_taskset },
    { "balance", "balance [on|off]", "the thread balancer, which evens out busy CPUs", NEEDS_NOTHING, cmd_balance },
    { "slabs", "slabs [on|off|flush]", "list the kmalloc slab caches, switch them, or flush them", NEEDS_NOTHING, cmd_slabs },
    { "heap",  "heap [check|top [N]|mark|leaks|info ADDRESS|test]", "find misuse of the kernel heap, and who holds its memory", NEEDS_NOTHING, cmd_heap },
    { "dma",   "dma [on|off]",     "show or switch DMA for disk transfers", NEEDS_DISK, cmd_dma },
    { "prof",  "prof start|stop|[TOP]", "profile the kernel: where the CPUs spend their time", NEEDS_NOTHING, cmd_prof },
    { "addr",  "addr ADDRESS",     "name the kernel function at a hex address", NEEDS_NOTHING, cmd_addr },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
