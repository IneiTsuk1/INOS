/* mmaptest: checks demand paging and mmap. Memory that is mapped but not
   touched costs no pages; touching a page maps it (one page fault);
   munmap gives pages back; a file can be mapped; the stack grows.
   Exits with the number of failures. Its children: "mmaptest after-unmap"
   and "mmaptest write-readonly" must crash, "mmaptest deep" recurses,
   "mmaptest oom" touches more memory than there is (the kernel must end
   it, and only it), "mmaptest limit" checks RLIMIT_AS. "mmaptest swap"
   tests swap (when it is on: swapon), "mmaptest file DIR" checks that a
   mapped file and the same file read and written are one ("mmaptest copied
   DIR": as far as that goes where the disk's blocks and the pages do not
   line up, so that the mapping has copies), and "mmaptest pressure" touches
   more than the free memory, which only works with swap. */
#include "libc.h"
#include "sys/sysinfo.h"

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

/* Pages there now, besides the program's own: those come when their code first
   runs, which may be in the middle of a test. */
static uint64_t not_image(const struct vm_stats *v) {
    return v->resident_pages - v->image_pages;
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

/* A program that execve started, and that only computes: its memory can go to
   swap too. It has 4 MiB, says so with a byte in the pipe (descriptor 9), and
   looks at them again after SIGUSR1. */
#define SPINNER_PAGES 1024
static volatile sig_atomic_t told;

static void on_told(int sig) {
    (void)sig;
    told = 1;
}

static int spinner(void) {
    signal(SIGUSR1, on_told);
    uint32_t *p = mmap(0, SPINNER_PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 2;
    for (uint32_t i = 0; i < SPINNER_PAGES; i++) p[i * 1024] = i * 2654435761u;
    if (write(9, "", 1) != 1) return 2;
    while (!told) { }
    for (uint32_t i = 0; i < SPINNER_PAGES; i++) if (p[i * 1024] != i * 2654435761u) return 3;
    struct vm_stats st;
    vmstat(&st);
    return st.swap_ins > 0 ? 0 : 4;
}

/* Does more fit than is free? Which program's pages go to swap for it is the
   kernel's choice, so none of its own may have to. */
static bool fits_with_swap(void) {
    int code = child("pressure");
    if (code != 0 && code != 4) printf("  (pressure ended with %d)\n", code);
    return code == 0 || code == 4;
}

static void test_swap_after_exec(void) {
    int ends[2], status = -1;
    char byte;
    if (pipe(ends) < 0) return check(false, "pipe");
    pid_t pid = fork();
    if (pid == 0) {
        dup2(ends[1], 9);
        execl("/bin/mmaptest", "mmaptest", "spinner", NULL);
        _exit(99);
    }
    close(ends[1]);
    bool ready = read(ends[0], &byte, 1) == 1;
    close(ends[0]);
    check(ready && fits_with_swap(), "the same next to a program that only computes");
    kill(pid, SIGUSR1);
    waitpid(pid, &status, 0);
    if (status) printf("  (status %x)\n", (unsigned)status);
    check(status == 0, "execve started it, and its memory went to swap too");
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
    check(fits_with_swap(), "8 MiB more than is free: it fits, with swap");
    test_swap_after_exec();
    return failures;
}

/* Item 83: a mapped file and the same file read and written are one. */
#define FILE_PAGES 5
#define FILE_BYTES (FILE_PAGES * 4096 - 1000)
static unsigned char bytes[FILE_PAGES * 4096], back[FILE_PAGES * 4096];

static bool file_is(int f, long at, long n) {
    return lseek(f, at, SEEK_SET) == at && read(f, back, (size_t)n) == n && memcmp(back, bytes + at, (size_t)n) == 0;
}

static bool write_at(int f, long at, long n) {
    return lseek(f, at, SEEK_SET) == at && write(f, bytes + at, (size_t)n) == n;
}

static int file_checks(const char *dir, bool one) {
    char path[64];
    snprintf(path, sizeof(path), "%s/mapped.dat", dir);
    for (int i = 0; i < FILE_BYTES; i++) bytes[i] = (unsigned char)(i * 11 + (i >> 12));
    int f = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(f >= 0 && write(f, bytes, FILE_BYTES) == FILE_BYTES, "make a file of 5 pages, the last one not full");
    unsigned char *mine = mmap(0, sizeof(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE, f, 0);
    unsigned char *later = mmap(0, sizeof(bytes), PROT_READ, MAP_PRIVATE, f, 0);
    unsigned char *all = mmap(0, sizeof(bytes), PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    if (f < 0 || mine == MAP_FAILED || later == MAP_FAILED || all == MAP_FAILED) return failures + 1;
    check(memcmp(mine, bytes, FILE_BYTES) == 0 && memcmp(later, bytes, FILE_BYTES) == 0, "private mappings show it");
    bool zero = true;
    for (int i = FILE_BYTES; i < FILE_PAGES * 4096; i++) if (mine[i] || all[i]) zero = false;
    check(zero, "past its end there are zeros");

    /* Private: ours alone. */
    mine[4096] ^= 0xFF;
    mine[FILE_BYTES - 1] ^= 0xFF;
    check(file_is(f, 0, FILE_BYTES) && all[4096] == bytes[4096], "a private write stays private");
    check(mprotect(later, sizeof(bytes), PROT_READ | PROT_WRITE) == 0, "mprotect lets the other one write");
    later[2 * 4096 + 5] ^= 0xFF;
    check(file_is(f, 0, FILE_BYTES), "that stays private too");

    /* Shared: the file itself, both ways, without msync. */
    all[3 * 4096 + 7] = bytes[3 * 4096 + 7] = 0xA5;
    all[FILE_BYTES - 1] = bytes[FILE_BYTES - 1] = 0x5A;
    check(!one || file_is(f, 0, FILE_BYTES), "read sees at once what a shared mapping wrote");
    memset(bytes + 4000, 0x3C, 5000);
    if (!one) msync(all, sizeof(bytes), MS_SYNC);
    check(write_at(f, 4000, 5000) && (!one || memcmp(all, bytes, FILE_BYTES) == 0),
          "a shared mapping sees at once what write wrote");
    check(munmap(all, sizeof(bytes)) == 0 && file_is(f, 0, FILE_BYTES), "and it is there after munmap");

    /* The file grows past what the mapping knew; then it goes. */
    all = mmap(0, sizeof(bytes), PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    all[0] = bytes[0] = 1;
    memset(bytes + FILE_BYTES, 0x77, 1000);
    check(write_at(f, FILE_BYTES, 1000), "the file grows while it is mapped");
    all[FILE_PAGES * 4096 - 4096] = bytes[FILE_PAGES * 4096 - 4096] = 2;
    check(msync(all, sizeof(bytes), MS_SYNC) == 0 && file_is(f, 0, FILE_PAGES * 4096), "msync keeps what was added");
    close(f);
    f = open(path, O_RDWR | O_TRUNC);
    all[4096] = 0xEE;                           /* nobody's now */
    check(munmap(all, sizeof(bytes)) == 0, "munmap after the file was emptied");
    check(write(f, bytes, FILE_BYTES) == FILE_BYTES && file_is(f, 0, FILE_BYTES), "new bytes are not touched by the old mapping");
    close(f);
    munmap(mine, sizeof(bytes));
    munmap(later, sizeof(bytes));
    check(unlink(path) == 0, "delete it");
    return failures;
}

/* The mapping policy (docs/memory.md): nothing is writable and executable, at
   once or one after the other. */
static void test_policy(void) {
    const int rw = PROT_READ | PROT_WRITE, rx = PROT_READ | PROT_EXEC;
    const int own = MAP_PRIVATE | MAP_ANONYMOUS;
    errno = 0;
    check(mmap(0, 4096, rw | PROT_EXEC, own, -1, 0) == MAP_FAILED && errno == EACCES, "no memory to write and to run");
    check(mmap(0, 4096, rx, own, -1, 0) == MAP_FAILED && errno == EACCES, "no code that is not a file's");
    char *data = mmap(0, 4096, rw, own, -1, 0);
    data[0] = (char)0xC3;                       /* ret */
    check(mprotect(data, 4096, rw | PROT_EXEC) == -1 && errno == EACCES, "data does not become code too");
    check(mprotect(data, 4096, rx) == -1 && errno == EACCES, "nor code instead");
    check(mprotect(data, 4096, PROT_NONE) == 0 && mprotect(data, 4096, rx) == -1, "nor by a detour");
    check(mprotect(data, 4096, rw) == 0 && data[0] == (char)0xC3, "it is still there, as data");
    munmap(data, 4096);
    char *code = (char *)((uintptr_t)test_policy & ~4095ul);
    check(mprotect(code, 4096, rw) == -1 && errno == EACCES, "a program cannot write to its own code");
    check(mprotect(code, 4096, rx) == 0, "which stays as it is");
    int f = open("/bin/mmaptest", O_RDONLY);
    char *file = mmap(0, 4096, rx, MAP_PRIVATE, f, 0);
    check(file != MAP_FAILED && memcmp(file, "\177ELF", 4) == 0, "a file may be mapped as code");
    check(mprotect(file, 4096, rw) == -1 && errno == EACCES, "but not written to then");
    if (file != MAP_FAILED) munmap(file, 4096);
    check(mmap(0, 4096, rx, MAP_SHARED, f, 0) == MAP_FAILED && errno == EACCES, "nor shared");
    close(f);
}

/* What a shared mapping wrote reaches the file, also if the mapping becomes
   read-only before it goes. */
static void test_protect_dirty(void) {
    char text[6] = "";
    int f = open("/tmp/protect.dat", O_RDWR | O_CREAT | O_TRUNC, 0600);
    check(f >= 0 && write(f, "before", 6) == 6, "make a file");
    char *p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    memcpy(p, "after!", 6);
    check(mprotect(p, 4096, PROT_READ) == 0 && munmap(p, 4096) == 0, "write to it through a mapping, then protect that");
    check(lseek(f, 0, SEEK_SET) == 0 && read(f, text, 6) == 6 && memcmp(text, "after!", 6) == 0, "the file has it");
    close(f);
    unlink("/tmp/protect.dat");
}

int main(void) {
    char arguments[32];
    args(arguments, sizeof(arguments));
    if (strncmp(arguments, "file ", 5) == 0) return file_checks(arguments + 5, true);
    if (strncmp(arguments, "copied ", 7) == 0) return file_checks(arguments + 7, false);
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
    if (strcmp(arguments, "spinner") == 0) return spinner();
    if (strcmp(arguments, "pressure") == 0) {
        /* 8 MiB more than is free: some of it has to go to swap. How much is
           free can change meanwhile (the memory of a program that just ended comes
           back a little later), so go on until 8 MiB came while there was next
           to nothing left. */
        enum { MORE = 2048, LOW = 1024, STEP = 64 };       /* pages; the kernel keeps 2 MiB free */
        struct sysinfo machine;
        struct vm_stats st;
        sysinfo(&machine);
        uint64_t most = machine.totalram * machine.mem_unit / 4096 + MORE, pages = 0;
        uint64_t *p = mmap(0, most * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return 2;
        for (int more = 0; more < MORE && pages + STEP <= most;) {
            for (int i = 0; i < STEP; i++, pages++) p[pages * 512] = pages * 2654435761u;
            vmstat(&st);
            if (st.free_pages < LOW) more += STEP;
        }
        for (uint64_t i = 0; i < pages; i++) {
            if (p[i * 512] != i * 2654435761u) return 3;    /* came back wrong */
        }
        if (pages + STEP > most) return 5;      /* all of the machine's memory, and it never ran low */
        vmstat(&st);
        return st.swap_ins > 0 ? 0 : 4;         /* 4: other programs' pages were enough */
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
    check(after.free_pages + 16 > before.free_pages, "it took (almost) no memory yet");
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
    check(heap != (char *)-1 && after.free_pages + 16 > before.free_pages, "a 32 MiB heap costs nothing until used");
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
    check(not_image(&after) - not_image(&before) == 2048, "2048 pages resident");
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
    check(not_image(&after) == not_image(&before), "every page went back");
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

    printf("The mapping policy:\n");
    test_policy();
    test_protect_dirty();

    printf("mmaptest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
