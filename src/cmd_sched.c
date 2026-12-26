/* Shell commands for the scheduler. */
#include "shell.h"
#include "cpu.h"
#include "mutex.h"
#include "print.h"
#include "sched.h"
#include "thread.h"
#include "tsc.h"

/* sched: what each CPU's scheduler did (also /proc/sched). */
static void cmd_sched(int argc, char **argv) {
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    sched_show();
}

/* ---- inversion ------------------------------------------------------------

   How long can a high-priority thread wait for a mutex? Three kinds of
   threads on one CPU: LOW (nice 10) holds the mutex and needs WORK_MS of
   CPU time before it lets go; HIGH (nice -10) then wants it; and MIDDLE
   ones (nice 0) want nothing but the CPU. HIGH must wait for what LOW still
   has to do, but every ms more is MIDDLE's: priority
   inversion, which priority inheritance (mutex.c) is for. LOW's work is
   longer than a time slice (50 ms), so it cannot do it all in one go. */

#define WORK_MS 100
#define ROUNDS  5
#define MIDDLE  3

static struct mutex contested;
MUTEX_STATS(inversion, &contested, "inversion");
static volatile bool low_has_it, stop_middle;
static volatile int ended;
static volatile uint64_t work_left;             /* LOW's, in TSC ticks */
static uint64_t high_waited, high_had_to;       /* and how much of that LOW's work took */

/* Use the CPU until work_left is 0. A step longer than a millisecond is
   not ours: somebody else had the CPU. */
static void work(void) {
    uint64_t last = tsc_now();
    while (work_left > 0) {
        uint64_t now = tsc_now(), step = now - last;
        last = now;
        if (step < tsc_per_ms) work_left -= step < work_left ? step : work_left;
    }
}

static void one_ended(void) {
    __atomic_add_fetch(&ended, 1, __ATOMIC_SEQ_CST);
}

static void low_thread(void *arg) {
    (void)arg;
    mutex_lock(&contested);
    low_has_it = true;
    work();
    mutex_unlock(&contested);
    one_ended();
}

static void middle_thread(void *arg) {
    (void)arg;
    while (!stop_middle) __asm__ volatile ("pause");
    one_ended();
}

static void high_thread(void *arg) {
    (void)arg;
    uint64_t start = tsc_now();
    high_had_to = work_left;
    mutex_lock(&contested);
    high_waited = tsc_now() - start;
    mutex_unlock(&contested);
    one_ended();
}

/* Start a thread on CPU `cpu` with this priority. */
static bool start_on(int cpu, int nice, const char *name, void (*entry)(void *)) {
    struct thread *t = thread_create_paused(name, entry, NULL);
    if (t == NULL) return false;
    t->nice = nice;
    t->affinity = (uint64_t)1 << cpu;
    thread_resume(t);
    return true;
}

/* One round, whose times are in high_waited and high_had_to. False: no memory. */
static bool inversion_round(int cpu) {
    int started = 0;
    low_has_it = stop_middle = false;
    ended = 0;
    work_left = WORK_MS * tsc_per_ms;
    if (!start_on(cpu, 10, "low", low_thread)) return false;
    started++;
    while (!low_has_it) thread_sleep(1);
    bool ok = true;
    for (int i = 0; i < MIDDLE && ok; i++) {
        ok = start_on(cpu, 0, "middle", middle_thread);
        started += ok;
    }
    if (ok) ok = start_on(cpu, -10, "high", high_thread);
    started += ok;
    /* LOW and HIGH end by themselves; then the others may. */
    while (ended < (ok ? 2 : 1)) thread_sleep(5);
    stop_middle = true;
    while (ended < started) thread_sleep(1);
    return ok;
}

/* Measure, and print a line. False: no memory. *lost: how much longer than it
   had to HIGH waited, in us, on average. */
static bool measure_inversion(const char *how, uint64_t *lost) {
    int cpu = cpu_count - 1;                    /* the shell's own is another, if there are two */
    uint64_t sum = 0, had_to = 0;
    for (int i = 0; i < ROUNDS; i++) {
        if (!inversion_round(cpu)) return false;
        sum += high_waited;
        had_to += high_had_to;
    }
    sum = tsc_to_us(sum) / ROUNDS;
    had_to = tsc_to_us(had_to) / ROUNDS;
    *lost = sum > had_to ? sum - had_to : 0;    /* no wait, if LOW was done before HIGH asked */
    kprintf("  %s: %4lu ms, of which %3lu ms for its holder's work and %4lu ms lost\n", how,
            sum / 1000, had_to / 1000, *lost / 1000);
    return true;
}

static void cmd_inversion(int argc, char **argv) {
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    bool before = mutex_inheritance();
    uint64_t without, with;
    kprintf("A high-priority thread waits for a mutex, on average of %d rounds:\n", ROUNDS);
    mutex_inheritance_set(false);
    bool ok = measure_inversion("without priority inheritance", &without);
    mutex_inheritance_set(true);
    ok = ok && measure_inversion("with priority inheritance   ", &with);
    mutex_inheritance_set(before);
    if (!ok) shell_error("inversion: out of memory\n");
    else if (with >= without / 2) shell_error("inversion: priority inheritance does not help\n");
}

const struct command sched_commands[] = {
    { "sched", "sched", "what each CPU does: use, threads, switches and waits", NEEDS_NOTHING, cmd_sched },
    { "inversion", "inversion", "how long a high-priority thread waits for a mutex that a low one holds, without and with priority inheritance", NEEDS_NOTHING, cmd_inversion },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
