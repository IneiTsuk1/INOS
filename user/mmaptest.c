/* mmaptest: checks demand paging and mmap. Memory that is mapped but not
   touched costs no pages; touching a page maps it (one page fault);
   munmap gives pages back; a file can be mapped; the stack grows.
   Exits with the number of failures. Its children: "mmaptest after-unmap"
   and "mmaptest write-readonly" must crash, "mmaptest deep" recurses,
   "mmaptest oom" touches more memory than there is (the kernel must end
   it, and only it), "mmaptest limit" checks RLIMIT_AS. "mmaptest swap"
   tests swap (when it is on: swapon), and "mmaptest pressure" touches
   more than the free memory, which only works with swap. */
#include "libc.h"

static int failures;

static void check(bool ok, const char *what) {
    printf("  %-50s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static inline uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static int child(const char *arguments) {
    int id = spawn_simple("mmaptest", arguments);
    int code = -1;
    if (id < 0 || wait_code(id, &code) != id) return -1;
    return code;
}

/* Use about 400 KiB of stack: far more than the 16 KiB stacks had. */
static __attribute__((noinline)) uint64_t deep(int n) {
    volatile char frame[4000];
    frame[0] = (char)n;
    frame[3999] = (char)n;
    if (n == 0) return 0;
    return deep(n - 1) + frame[0] + frame[3999];
}

/* Swap: pages written out with MADV_PAGEOUT come back as they were, in
   this program and in a forked child. Returns the number of failures. */
static int child_checks(uint64_t *p, uint64_t pages) {
    for (uint64_t i = 0; i < pages; i++) {
        if (p[i * 512] != i * 7 + 1 || p[i * 512 + 511] != i) return 1;
    }
    p[0] = 99;                                  /* its own copy now */
    return 0;
}

static int test_swap(void) {
    printf("Swap:\n");
    enum { PAGES = 1024 };                      /* 4 MiB */
    uint64_t *p = mmap(0, PAGES * 4096ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (uint64_t i = 0; i < PAGES; i++) {
        p[i * 512] = i * 7 + 1;
        p[i * 512 + 511] = i;
    }
    struct vm_stats before, after;
    vmstat(&before);
    int paged_out = madvise(p, PAGES * 4096ull, MADV_PAGEOUT);
    vmstat(&after);                             /* before printing: printf may touch a new stack page */
    check(paged_out == 0, "MADV_PAGEOUT on 4 MiB");
    check(after.swapped_pages - before.swapped_pages == PAGES, "all 1024 pages went to swap");
    check(before.resident_pages - after.resident_pages == PAGES, "and left RAM");
    pid_t pid = fork();
    if (pid == 0) _exit(child_checks(p, PAGES));
    int status = -1;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "a forked child reads them back right");
    bool same = true;
    for (uint64_t i = 0; i < PAGES; i++) {
        if (p[i * 512] != i * 7 + 1 || p[i * 512 + 511] != i) same = false;
    }
    vmstat(&after);
    check(same, "so does the parent (the child's write is not seen)");
    check(after.swap_ins - before.swap_ins == PAGES && after.swapped_pages == before.swapped_pages,
          "1024 swap-ins: all back in RAM");
    madvise(p, PAGES * 4096ull, MADV_PAGEOUT);
    check(munmap(p, PAGES * 4096ull) == 0, "munmap of pages in swap");
    vmstat(&after);
    check(after.swapped_pages == before.swapped_pages, "frees their slots");
    uint64_t *q = mmap(0, 16 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(mlock(q, 16 * 4096) == 0 && madvise(q, 16 * 4096, MADV_PAGEOUT) == 0, "mlock, then MADV_PAGEOUT");
    vmstat(&after);
    check(after.swapped_pages == before.swapped_pages, "locked pages stay in RAM");
    munmap(q, 16 * 4096);
    check(child("pressure") == 0, "8 MiB more than is free: it fits, with swap");
    return failures;
}

int main(void) {
    char arguments[32];
    args(arguments, sizeof(arguments));
    if (strcmp(arguments, "after-unmap") == 0) {
        char *p = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        p[0] = 1;
        munmap(p, 8192);
        p[0] = 2;                               /* must crash */
        return 0;
    }
    if (strcmp(arguments, "write-readonly") == 0) {
        char *p = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p[0] != 0) return 1;                /* reading is fine */
        p[0] = 1;                               /* writing must crash */
        return 0;
    }
    if (strcmp(arguments, "deep") == 0) return deep(100) > 0 ? 0 : 1;
    if (strcmp(arguments, "swap") == 0) return test_swap();
    if (strcmp(arguments, "pressure") == 0) {
        /* 8 MiB more than is free: some of it has to go to swap. */
        struct vm_stats st;
        vmstat(&st);
        uint64_t pages = st.free_pages + 2048;
        uint64_t *p = mmap(0, pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return 2;
        for (uint64_t i = 0; i < pages; i++) p[i * 512] = i * 2654435761u;
        for (uint64_t i = 0; i < pages; i++) {
            if (p[i * 512] != i * 2654435761u) return 3;    /* came back wrong */
        }
        vmstat(&st);
        return st.swap_ins > 0 ? 0 : 4;
    }
    if (strcmp(arguments, "oom") == 0) {
        /* 1 GiB, more than the machine has: touch it all. */
        uint64_t size = 1ull << 30;
        char *p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
        if (p == MAP_FAILED) return 2;
        for (uint64_t i = 0; i < size; i += 4096) p[i] = 1;
        return 3;                               /* must not get here */
    }
    if (strcmp(arguments, "limit") == 0) {
        /* 16 MiB of address space in all: a 64 MiB mmap must fail cleanly. */
        struct rlimit r = { 16 << 20, 16 << 20 };
        if (setrlimit(RLIMIT_AS, &r) != 0) return 2;
        if (mmap(0, 64 << 20, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED || errno != ENOMEM) return 3;
        if (sbrk(32 << 20) != (void *)-1) return 4;
        void *small = mmap(0, 1 << 20, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return small == MAP_FAILED ? 5 : 0;
    }

    printf("Demand paging:\n");
    struct vm_stats before, after;
    vmstat(&before);
    uint64_t size = 64ull << 20;                /* 64 MiB */
    char *p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    vmstat(&after);
    check(p != (char *)-1, "mmap 64 MiB");
    check(before.free_pages - after.free_pages < 16, "it took (almost) no memory yet");
    for (uint64_t i = 0; i < size; i += 1 << 20) p[i] = (char)(i >> 20);
    vmstat(&after);
    check(after.faults - before.faults == 64 && after.mapped_pages == 64,
          "touching 64 pages: 64 faults, 64 pages mapped");
    bool zero_and_kept = true;
    for (uint64_t i = 0; i < size; i += 1 << 20) {
        if (p[i] != (char)(i >> 20) || p[i + 1] != 0) zero_and_kept = false;
    }
    check(zero_and_kept, "the pages start zeroed and keep what was written");

    uint64_t free_before = after.free_pages;
    check(munmap(p + (8 << 20), 8 << 20) == 0, "munmap 8 MiB from the middle");
    vmstat(&after);
    /* The free pages are the whole machine's: something else may take one or two meanwhile. */
    check(after.mapped_pages == 56 && after.free_pages + 4 >= free_before + 8, "its 8 pages went back");
    check(munmap(p, size) == 0, "munmap the rest");
    check(child("after-unmap") == 139, "touching an unmapped page crashes");
    check(child("write-readonly") == 139, "writing to a read-only mapping crashes");

    /* A file. */
    int f = open("/home/welcome.txt", O_RDONLY);
    char direct[64] = {0};
    read(f, direct, 63);
    char *mapped = mmap(0, 4096, PROT_READ, MAP_PRIVATE, f, 0);
    check(mapped != (char *)-1 && memcmp(mapped, direct, 63) == 0, "mmap a file shows its bytes");
    close(f);
    munmap(mapped, 4096);

    /* The heap (brk) is lazy too: 32 MiB at once, used sparsely. */
    vmstat(&before);
    char *heap = memory(8192);
    vmstat(&after);
    check(heap != (char *)-1 && before.free_pages - after.free_pages < 16, "a 32 MiB heap costs nothing until used");
    heap[0] = 1;
    heap[(32 << 20) - 1] = 1;
    vmstat(&after);
    check(after.faults - before.faults == 2, "two pages used: two faults");
    memory(0);

    check(child("deep") == 0, "the stack grows to 400 KiB on demand");

    /* 2 MiB pages: one fault maps 2 MiB. */
    printf("Huge pages:\n");
    vmstat(&before);
    uint64_t hsize = 8ull << 20;
    char *h = mmap(0, hsize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
    check(h != MAP_FAILED && ((uint64_t)h & ((2 << 20) - 1)) == 0, "mmap 8 MiB MAP_HUGETLB: 2 MiB aligned");
    for (uint64_t i = 0; i < hsize; i += 4096) h[i] = (char)(i >> 12);
    vmstat(&after);
    check(after.faults - before.faults == 4 && after.huge_pages - before.huge_pages == 4,
          "writing all 8 MiB: 4 faults, 4 huge pages");
    check(after.resident_pages - before.resident_pages == 2048, "2048 pages resident");
    check(mprotect(h + 4096, 4096, PROT_READ) == 0, "mprotect one 4 KiB page inside one");
    h[8192] = 7;                                /* its neighbours stay writable */
    bool kept = true;
    for (uint64_t i = 0; i < hsize; i += 4096) {
        char want = i == 8192 ? 7 : (char)(i >> 12);
        if (h[i] != want) kept = false;
    }
    check(kept, "the split page keeps every byte");
    check(munmap(h + (2 << 20) + 4096, 4096) == 0 && h[(2 << 20) + 8192] == (char)(((2 << 20) + 8192) >> 12),
          "munmap 4 KiB from the middle of another");
    check(munmap(h, hsize) == 0, "munmap all of it");
    vmstat(&after);
    check(after.resident_pages == before.resident_pages, "every page went back");
    char *n = mmap(0, 4 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(madvise(n, 4 << 20, MADV_HUGEPAGE) == 0, "madvise MADV_HUGEPAGE");
    vmstat(&before);
    n[100] = 1;
    vmstat(&after);
    check(after.huge_pages - before.huge_pages == 1, "and the next fault maps 2 MiB");
    munmap(n, 4 << 20);

    /* Out of memory: the program that asks too much ends; nothing else. */
    printf("Out of memory:\n");
    check(child("limit") == 0, "RLIMIT_AS: mmap and sbrk past it fail with ENOMEM");
    uint64_t free_before_oom = after.free_pages;
    check(child("oom") == 128 + SIGKILL, "touching 1 GiB with 256 MiB of RAM: killed (SIGKILL)");
    /* Its pages are freed when its thread is cleaned up, just after. */
    for (int tries = 0; tries < 100; tries++) {
        vmstat(&after);
        if (after.free_pages + 64 >= free_before_oom) break;
        usleep(10000);
    }
    check(after.free_pages + 64 >= free_before_oom, "and all its memory came back");

    /* What a fault costs, against mapping every page up front. */
    enum { PAGES = 2048 };
    uint64_t t0 = rdtsc();
    char *lazy = mmap(0, PAGES * 4096ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < PAGES; i++) lazy[i * 4096] = 1;
    uint64_t t1 = rdtsc();
    char *eager = mmap(0, PAGES * 4096ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    for (int i = 0; i < PAGES; i++) eager[i * 4096] = 1;
    uint64_t t2 = rdtsc();
    munmap(lazy, PAGES * 4096ull);
    munmap(eager, PAGES * 4096ull);
    printf("  8 MiB touched: on demand %lu cycles a page, populated up front %lu\n",
           (t1 - t0) / PAGES, (t2 - t1) / PAGES);

    printf("mmaptest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
