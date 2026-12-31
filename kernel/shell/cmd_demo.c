/* Demonstrations, most from the guide's steps: races, overflows and other mistakes on
   purpose, and the protections against them. */
#include "shell.h"
#include "cpu.h"
#include "heap.h"
#include "kstack.h"
#include "line.h"
#include "lock.h"
#include "memory.h"
#include "panic_test.h"
#include "pmm.h"
#include "print.h"
#include "protect.h"
#include "smpcall.h"
#include "string.h"
#include "thread.h"
#include "timer.h"
#include "tlb.h"
#include "user.h"
#include "vfs.h"
#include "vmm.h"

/* A slow job for a background thread: count the primes below 3000000. */
static void count_primes(void *arg) {
    (void)arg;
    uint64_t start = timer_ticks();
    uint32_t count = 0;
    for (uint32_t n = 2; n < 3000000; n++) {
        bool prime = true;
        for (uint32_t d = 2; d * d <= n; d++) {
            if (n % d == 0) { prime = false; break; }
        }
        if (prime) count++;
    }
    uint64_t took = timer_ticks() - start;
    kprintf("\n[primes] %u primes below 3000000, took %lu.%02lu s\n", count, took / 100, took % 100);
}

static void cmd_spawn(int argc, char **argv) {
    (void)argc; (void)argv;
    int id = thread_create("primes", count_primes, NULL);
    if (id >= 0) kprintf("Started thread %d\n", id);
    else shell_error("Out of memory\n");
}

/* The race demo: two threads add 1 to the same counter many times. */
#define RACE_ROUNDS 20000000

static volatile uint64_t race_counter;
static int race_finished;
static bool race_use_lock;
static struct lock race_lock;      /* protects race_counter      */
static struct lock finish_lock;    /* protects race_finished     */

static void race_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < RACE_ROUNDS; i++) {
        if (race_use_lock) lock_acquire(&race_lock);
        uint64_t value = race_counter;   /* 1. read   */
        value = value + 1;               /* 2. change */
        for (volatile int j = 0; j < 5; j++) { }   /* pretend the change takes some work */
        race_counter = value;            /* 3. write  */
        if (race_use_lock) lock_release(&race_lock);
    }
    lock_acquire(&finish_lock);
    bool last_one = ++race_finished == 2;
    lock_release(&finish_lock);
    if (last_one) {
        kprintf("\n[race] counter = %lu, expected %u%s\n", race_counter, 2 * RACE_ROUNDS,
                race_counter == 2 * RACE_ROUNDS ? " (correct)" : " (updates were lost!)");
    }
}

static void cmd_race(int argc, char **argv) {
    bool use_lock = argc == 2 && strcmp(argv[1], "lock") == 0;
    race_counter = 0;
    race_finished = 0;
    race_use_lock = use_lock;
    thread_create("race", race_worker, NULL);
    thread_create("race", race_worker, NULL);
    kprintf("Two threads are each adding 1 to a counter %u times%s.\n",
            RACE_ROUNDS, use_lock ? ", with a lock" : "");
}

/* The mutex demo (step 36): four threads read the same file from the
   disk over and over, so they keep wanting the file system at once. */
#define READER_ROUNDS 100

static void reader(void *arg) {
    (void)arg;
    uint64_t start = timer_ticks();
    for (int i = 0; i < READER_ROUNDS; i++) {
        struct vfs_node file;
        if (!vfs_find("/bin/cat", &file)) return;
        kfree(vfs_read_file(&file));
    }
    uint64_t took = timer_ticks() - start;
    kprintf("[reader] thread %d read /bin/cat %d times in %lu.%02lu s\n",
            thread_current()->id, READER_ROUNDS, took / 100, took % 100);
}

static void cmd_readers(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = 0; i < 4; i++) thread_create("reader", reader, NULL);
}

/* The TLB demo (step 38): show a stale TLB entry on another CPU. */
#define DEMO_ADDRESS TLB_DEMO_PAGE      /* an unused kernel address */

static void read_demo_byte(void *arg) {
    *(char *)arg = *(volatile char *)DEMO_ADDRESS;
}

static void cmd_tlbdemo(int argc, char **argv) {
    (void)argc; (void)argv;
    int other = -1;
    uint64_t flags = interrupts_off();
    for (int i = 0; i < cpu_count; i++) {
        if (cpus[i].online && &cpus[i] != cpu_current()) { other = i; break; }
    }
    int me = cpu_current()->index;
    interrupts_restore(flags);
    if (other < 0) {
        shell_error("tlbdemo: needs a second CPU\n");
        return;
    }
    uint64_t a = pmm_alloc_page(), b = pmm_alloc_page();
    memset(phys_to_virt(a), 'A', PAGE_SIZE);
    memset(phys_to_virt(b), 'B', PAGE_SIZE);
    char seen;

    vmm_map(DEMO_ADDRESS, a, PTE_WRITABLE | PTE_NO_EXECUTE);
    smp_call(other, read_demo_byte, &seen);
    kprintf("1. The address points at page A. CPU %d reads: %c\n", other, seen);

    vmm_map(DEMO_ADDRESS, b, PTE_WRITABLE | PTE_NO_EXECUTE);   /* invlpg on this CPU only */
    smp_call(me, read_demo_byte, &seen);
    kprintf("2. Now it points at page B. CPU %d reads: %c\n", me, seen);
    smp_call(other, read_demo_byte, &seen);
    kprintf("   but CPU %d still reads: %c%s\n", other, seen,
            seen == 'A' ? "  (a stale TLB entry!)" : "");

    tlb_shootdown(DEMO_ADDRESS, DEMO_ADDRESS + PAGE_SIZE);
    smp_call(other, read_demo_byte, &seen);
    kprintf("3. After a TLB shootdown, CPU %d reads: %c\n", other, seen);

    vmm_unmap(DEMO_ADDRESS);
    tlb_shootdown(DEMO_ADDRESS, DEMO_ADDRESS + PAGE_SIZE);
    pmm_free_page(a);
    pmm_free_page(b);
}

/* overflow: a kernel thread that calls itself until its stack runs out
   (step 40). Each call keeps 1 KiB of local data, so a 16 KiB stack lasts
   about 15 calls. No printing inside: the thread must not die while it
   holds the console lock. */
static volatile int deepest;

static int recurse(int depth) {
    char data[1024];
    data[0] = (char)depth;
    /* Tell the compiler the array's address is used: it must keep all of it. */
    __asm__ volatile ("" : : "r"(data) : "memory");
    deepest = depth;
    if (depth == 1000000) return 0;         /* never reached: the stack runs out first */
    return recurse(depth + 1) + data[0];    /* work after the call: no tail call */
}

/* The same with one frame that is bigger than a guard page, of which only the
   far end is used: past the guard, in the stack of another thread, if the
   compiler did not touch every page on the way (-fstack-clash-protection). */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wframe-larger-than"
static __attribute__((noinline)) void big_frame(void) {
    char data[KSTACK_SIZE + PAGE_SIZE / 2];
    __asm__ volatile ("" : : "r"(data) : "memory");
    data[0] = 1;
    __asm__ volatile ("" : : "r"(data) : "memory");
    deepest = 1;
}
#pragma clang diagnostic pop

static void overflow_thread(void *arg) {
    if (arg) big_frame();
    else recurse(1);
}

static void cmd_overflow(int argc, char **argv) {
    bool big = argc == 2 && strcmp(argv[1], "big") == 0;
    if (argc != 1 && !big) {
        shell_usage(argv[0]);
        return;
    }
    deepest = 0;
    int id = thread_create("overflow", overflow_thread, big ? (void *)1 : NULL);
    if (id < 0) return;
    if (big) kprintf("Started thread %d, with a frame bigger than its stack...\n", id);
    else kprintf("Started thread %d, which calls itself forever...\n", id);
    thread_sleep(500);
    if (!big) kprintf("It got %d calls deep before its stack ran out.\n", deepest);
    else if (deepest == 0) kprintf("It ended at the guard page.\n");
    else shell_error("overflow: it stepped over the guard page\n");
}

/* smash NAME: a kernel thread with a classic buffer overflow (step 40).
   It copies NAME into a 16-byte array without checking the length. A long
   NAME runs past the array, over the canary, towards the return address. */
static char smash_text[LINE_MAX];

__attribute__((no_sanitize("undefined")))      /* its bug is there on purpose */
static void greet_thread(void *arg) {
    const char *text = arg;
    char name[16];
    int i = 0;
    while (text[i] != '\0') {          /* bug: no check that it fits in name */
        name[i] = text[i];
        i++;
    }
    name[i] = '\0';
    kprintf("Hello, %s!\n", name);
}                                       /* the canary check runs here */

/* canary: every thread's canary. A real kernel keeps them secret; we show
   them to see that each thread has its own (step 40). */
static void cmd_canary(int argc, char **argv) {
    (void)argc;
    (void)argv;
    thread_list_canaries();
}

static void cmd_smash(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    size_t length = strlen(argv[1]);
    if (length >= sizeof(smash_text)) length = sizeof(smash_text) - 1;
    memcpy(smash_text, argv[1], length);
    smash_text[length] = '\0';
    kprintf("Copying %lu bytes into a 16-byte array...\n", length + 1);
    thread_create("greet", greet_thread, smash_text);
    thread_sleep(200);
}

/* aslr [on|off]: show or switch stack randomisation (step 41), and say
   where the kernel itself is (KASLR, item 75). The kernel shell is the
   machine's root console, so it may see that; programs cannot. */
static void cmd_aslr(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        user_set_aslr(strcmp(argv[1], "on") == 0);
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    kprintf("ASLR: %s\n", user_aslr() ? "on, each program gets its stack at a random place"
                                       : "off, every program gets the same stack");
    uint64_t slide = vmm_kernel_slide();
    kprintf("KASLR: the kernel is at %p, ", (void *)vmm_kernel_base());
    if (slide) kprintf("%lu KiB above where it was linked\n", slide / 1024);
    else shell_error("where it was linked: not moved (kaslr: no in limine.conf?)\n");
}

/* protect [on|off]: show SMEP and SMAP, or switch them on every CPU (step 39). */
static void cmd_protect(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        protect_set(strcmp(argv[1], "on") == 0);
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    protect_status();
}

/* panic KIND: a bug on purpose that the kernel cannot survive (panic_test.c). */
static void cmd_panic(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    if (!panic_test(argv[1])) shell_error("panic: KIND is %s\n", panic_test_kinds);
    else shell_error("panic: still here\n");
}

const struct command demo_commands[] = {
    { "spawn",  "spawn",             "count primes in a background thread",      NEEDS_NOTHING, cmd_spawn },
    { "race",   "race [lock]",       "show a race between two threads",          NEEDS_NOTHING, cmd_race },
    { "readers", "readers",          "four threads read a file at once",         NEEDS_FILES,   cmd_readers },
    { "tlbdemo", "tlbdemo",          "show a stale TLB entry on another CPU",    NEEDS_NOTHING, cmd_tlbdemo },
    { "overflow", "overflow [big]",  "overflow a kernel thread's stack",         NEEDS_NOTHING, cmd_overflow },
    { "smash",  "smash NAME",        "overflow a buffer on a kernel stack",      NEEDS_NOTHING, cmd_smash },
    { "canary", "canary",            "show each thread's stack canary",          NEEDS_NOTHING, cmd_canary },
    { "aslr",   "aslr [on|off]",     "show or switch stack randomisation",       NEEDS_NOTHING, cmd_aslr },
    { "panic",  "panic KIND",        "stop the whole machine with a bug on purpose (a test)", NEEDS_NOTHING, cmd_panic },
    { "protect", "protect [on|off]", "show or switch SMEP and SMAP",             NEEDS_NOTHING, cmd_protect },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
