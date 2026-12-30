#include "balance.h"
#include "irq.h"
#include "edu.h"
#include "msix.h"
#include "cpu.h"
#include "suspend.h"
#include "thread.h"
#include "print.h"
#include "tsc.h"

/* Every interrupt the balancer can move, whatever kind it is: an I/O APIC
   input, an MSI, or one MSI-X queue. */
struct source {
    char name[24];
    uint64_t (*count)(int n);       /* how many times it has come */
    int (*target)(int n);           /* the CPU it goes to now */
    bool (*route)(int n, int cpu);  /* send it to another CPU */
    int n;                          /* which IRQ or queue */
    uint64_t last_count;
    uint64_t rate;                  /* per second, over the last second */
};

#define MAX_SOURCES 24
static struct source sources[MAX_SOURCES];
static int source_count;
static volatile bool enabled;
static uint64_t last_tsc[MAX_CPUS], last_idle[MAX_CPUS];
static uint64_t busy[MAX_CPUS];     /* percent, over the last second */
static uint64_t last_switches[MAX_CPUS], switches[MAX_CPUS], worst_wait[MAX_CPUS];
static uint64_t moves;

/* Adapters, so every kind of source looks the same. */
static uint64_t ioapic_count(int n) { return irq_count(n); }
static int ioapic_target(int n) { return irq_target(n); }
static bool ioapic_route(int n, int cpu) { return irq_route(n, cpu); }
static uint64_t msi_count(int n) { (void)n; return edu_total(); }
static int msi_target(int n) { (void)n; return edu_target(); }
static bool msi_route(int n, int cpu) { (void)n; return edu_route(cpu); }
static uint64_t queue_count(int n) { return msix_total(n); }
static int queue_target(int n) { return msix_target(n); }
static bool queue_route(int n, int cpu) { return msix_route(n, cpu); }

static void add(const char *name, int n, uint64_t (*count)(int), int (*target)(int),
                bool (*route)(int, int)) {
    if (source_count == MAX_SOURCES) return;
    struct source *s = &sources[source_count++];
    int i = 0;
    for (; name[i] && i < (int)sizeof(s->name) - 4; i++) s->name[i] = name[i];
    if (n >= 0) {                                   /* "IRQ 1", "queue 2" */
        s->name[i++] = ' ';
        if (n >= 10) s->name[i++] = '0' + n / 10;
        s->name[i++] = '0' + n % 10;
    }
    s->name[i] = '\0';
    s->count = count;
    s->target = target;
    s->route = route;
    s->n = n < 0 ? 0 : n;
    s->last_count = count(s->n);
}

/* Measure the last second: each CPU's busy share, each source's rate. */
static void measure(void) {
    for (int c = 0; c < cpu_count; c++) {
        /* From the TSC: an idle CPU may have its timer stopped. */
        uint64_t now = tsc_now(), idle = cpu_idle_tsc(c);
        uint64_t dt = now - last_tsc[c], di = idle - last_idle[c];
        busy[c] = dt && di < dt ? 100 - di * 100 / dt : 0;
        last_tsc[c] = now;
        last_idle[c] = idle;
        uint64_t all = __atomic_load_n(&cpus[c].switches, __ATOMIC_RELAXED);
        switches[c] = dt ? (all - last_switches[c]) * tsc_per_ms * 1000 / dt : 0;
        last_switches[c] = all;
        worst_wait[c] = tsc_to_us(cpu_take_recent_wait(c));
    }
    for (int i = 0; i < source_count; i++) {
        uint64_t now = sources[i].count(sources[i].n);
        sources[i].rate = now - sources[i].last_count;
        sources[i].last_count = now;
    }
}

/* How loaded a CPU looks: its busy share, plus one point for every 10
   interrupts a second already given to it in this round. */
static uint64_t score(int cpu, const uint64_t *given) {
    return busy[cpu] + given[cpu] / 10;
}

/* One round: hand out the sources, busiest first, each to the CPU with
   the lowest score. Only move a source if that is clearly better than
   where it is (20 points), so interrupts do not hop to and fro. */
static void rebalance(void) {
    uint64_t given[MAX_CPUS] = { 0 };
    bool done[MAX_SOURCES] = { false };
    for (int round = 0; round < source_count; round++) {
        int pick = -1;
        for (int i = 0; i < source_count; i++) {
            if (!done[i] && (pick < 0 || sources[i].rate > sources[pick].rate)) pick = i;
        }
        struct source *s = &sources[pick];
        done[pick] = true;
        int now = s->target(s->n);
        if (s->rate == 0) {                         /* quiet: leave it where it is */
            continue;
        }
        int best = now;
        for (int c = 0; c < cpu_count; c++) {
            if (cpus[c].online && score(c, given) < score(best, given)) best = c;
        }
        if (best != now && score(best, given) + 20 < score(now, given) && s->route(s->n, best)) {
            kprintf("[irqbalance] %s (%lu a second): CPU %d -> CPU %d\n", s->name, s->rate, now, best);
            moves++;
            now = best;
        }
        given[now] += s->rate;
    }
}

/* Threads are balanced every quarter second, interrupts every second. */
static void balance_thread(void *arg) {
    (void)arg;
    for (int round = 1;; round++) {
        thread_sleep(250);
        if (suspend_active()) continue;         /* there is nothing to share out */
        thread_balance();
        if (round % 4) continue;
        measure();
        if (enabled) rebalance();
    }
}

void balance_init(void) {
    for (int irq = 0; irq < 16; irq++) {
        if (irq_balanceable(irq)) add("IRQ", irq, ioapic_count, ioapic_target, ioapic_route);
    }
    if (edu_present()) add("edu MSI", -1, msi_count, msi_target, msi_route);
    if (msix_present()) {
        for (int q = 0; q < MSIX_QUEUES; q++) add("e1000e queue", q, queue_count, queue_target, queue_route);
    }
    thread_create("irqbalance", balance_thread, NULL);
}

void balance_set(bool on) {
    enabled = on;
}

bool balance_on(void) {
    return enabled;
}

void balance_recent(int cpu, struct cpu_recent *out) {
    out->busy = busy[cpu];
    out->switches = switches[cpu];
    out->worst_wait_us = worst_wait[cpu];
}

void balance_show(void) {
    kprintf("irqbalance is %s, %lu moves so far. Over the last second:\n", enabled ? "on" : "off", moves);
    for (int c = 0; c < cpu_count; c++) kprintf("  CPU %d  %3lu%% busy\n", c, busy[c]);
    for (int i = 0; i < source_count; i++) {
        kprintf("  %s: %lu a second, on CPU %d\n", sources[i].name, sources[i].rate,
                sources[i].target(sources[i].n));
    }
}
