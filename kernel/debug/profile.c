#include "profile.h"
#include "cpu.h"
#include "heap.h"
#include "ksyms.h"
#include "lock.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "lapic.h"

#define MAX_SAMPLES  65536          /* kernel addresses: 512 KiB, a minute on 1 busy CPU */
#define MAX_PROGRAMS 16
#define MAX_FUNCTIONS 512           /* different functions in one report */

static volatile bool running;
static uint64_t samples[MAX_SAMPLES];
static uint64_t kernel_samples;     /* atomic: the next free slot in samples[] */
static uint64_t idle_samples, user_samples;

static struct {
    char name[16];
    uint64_t count;
} programs[MAX_PROGRAMS];
static int program_count;
static struct lock programs_lock;

void profile_start(void) {
    running = false;
    __atomic_store_n(&kernel_samples, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&idle_samples, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&user_samples, 0, __ATOMIC_SEQ_CST);
    lock_acquire(&programs_lock);
    program_count = 0;
    lock_release(&programs_lock);
    __atomic_store_n(&running, true, __ATOMIC_SEQ_CST);
    /* Idle CPUs may have stopped their timers (tickless idle): wake them,
       so their idle loops start them again, at the profiler's speed. */
    struct cpu *me = cpu_current();
    for (int i = 0; i < cpu_count; i++) {
        if (&cpus[i] != me && cpus[i].online) lapic_send_ipi(cpus[i].lapic_id, IPI_VECTOR);
    }
}

void profile_stop(void) {
    __atomic_store_n(&running, false, __ATOMIC_SEQ_CST);
}

bool profile_running(void) {
    return running;
}

/* Interrupts are off here: we are in the timer's interrupt handler. */
void profile_tick(const struct interrupt_frame *frame) {
    if (!running) return;
    struct cpu *c = cpu_current();
    if ((frame->cs & 3) == 3) {
        __atomic_add_fetch(&user_samples, 1, __ATOMIC_RELAXED);
        struct thread *t = c->current;
        lock_acquire(&programs_lock);
        int i = 0;
        while (i < program_count && strcmp(programs[i].name, t->name) != 0) i++;
        if (i == program_count && program_count < MAX_PROGRAMS) {
            memcpy(programs[i].name, t->name, sizeof(programs[i].name));
            programs[i].name[sizeof(programs[i].name) - 1] = '\0';
            programs[i].count = 0;
            program_count++;
        }
        if (i < program_count) programs[i].count++;
        lock_release(&programs_lock);
    } else if (c->current == c->idle) {
        __atomic_add_fetch(&idle_samples, 1, __ATOMIC_RELAXED);
    } else {
        uint64_t n = __atomic_fetch_add(&kernel_samples, 1, __ATOMIC_RELAXED);
        if (n < MAX_SAMPLES) samples[n] = frame->rip;
    }
}

struct function_count {
    uint64_t start;
    const char *name;
    uint64_t count;
};

/* "12.3%" of `total`, right-aligned in 6 characters. */
static void print_percent(uint64_t part, uint64_t total) {
    uint64_t tenths = total ? (part * 1000 + total / 2) / total : 0;
    kprintf("%3lu.%lu%%", tenths / 10, tenths % 10);
}

void profile_report(int top) {
    uint64_t kernel = __atomic_load_n(&kernel_samples, __ATOMIC_SEQ_CST);
    uint64_t idle = __atomic_load_n(&idle_samples, __ATOMIC_SEQ_CST);
    uint64_t user = __atomic_load_n(&user_samples, __ATOMIC_SEQ_CST);
    uint64_t total = kernel + idle + user;
    kprintf("%lu samples at %d Hz on each CPU%s:\n", total, 100 * PROFILE_SPEEDUP,
            running ? " (still running)" : "");
    if (total == 0) return;
    kprintf("  kernel "); print_percent(kernel, total);
    kprintf("   programs "); print_percent(user, total);
    kprintf("   idle "); print_percent(idle, total);
    kprintf("\n");
    if (kernel > MAX_SAMPLES) {
        kprintf("  (only the first %d kernel samples were kept)\n", MAX_SAMPLES);
        kernel = MAX_SAMPLES;
    }

    /* Count the kernel samples by function. */
    struct function_count *f = kmalloc(MAX_FUNCTIONS * sizeof(*f));
    if (f == NULL) {
        kprintf("prof: out of memory\n");
        return;
    }
    int functions = 0;
    uint64_t unknown = 0;
    for (uint64_t i = 0; i < kernel; i++) {
        uint64_t start;
        const char *name = ksyms_lookup(samples[i], &start, NULL);
        if (name == NULL) {
            unknown++;
            continue;
        }
        int j = 0;
        while (j < functions && f[j].start != start) j++;
        if (j == functions) {
            if (functions == MAX_FUNCTIONS) {
                unknown++;
                continue;
            }
            f[functions++] = (struct function_count){ start, name, 0 };
        }
        f[j].count++;
    }
    /* Busiest first (insertion sort: a few hundred at most). */
    for (int i = 1; i < functions; i++) {
        struct function_count x = f[i];
        int j = i;
        while (j > 0 && f[j - 1].count < x.count) {
            f[j] = f[j - 1];
            j--;
        }
        f[j] = x;
    }
    if (kernel) {
        kprintf("Busiest kernel functions (%% of kernel samples):\n");
        for (int i = 0; i < functions && i < top; i++) {
            kprintf("  ");
            print_percent(f[i].count, kernel);
            kprintf(" %6lu  %s\n", f[i].count, f[i].name);
        }
        if (unknown) {
            kprintf("  ");
            print_percent(unknown, kernel);
            kprintf(" %6lu  (no symbol)\n", unknown);
        }
    }
    kfree(f);

    /* Copy the program counts out, and print them without the lock. */
    static struct { char name[16]; uint64_t count; } copy[MAX_PROGRAMS];
    lock_acquire(&programs_lock);
    int n = program_count;
    memcpy(copy, programs, sizeof(copy));
    lock_release(&programs_lock);
    if (n) kprintf("Programs (%% of all samples):\n");
    for (int i = 0; i < n; i++) {
        kprintf("  ");
        print_percent(copy[i].count, total);
        kprintf(" %6lu  %s\n", copy[i].count, copy[i].name);
    }
}
