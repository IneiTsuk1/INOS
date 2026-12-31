/* The scheduler's statistics, for people and for programs. */
#include "sched_stats.h"
#include "balance.h"
#include "cpu.h"
#include "print.h"
#include "thread.h"
#include "tsc.h"

/* What share of `whole` is `part`, in percent. */
static uint64_t percent(uint64_t part, uint64_t whole) {
    return whole ? part * 100 / whole : 0;
}

static uint64_t average_us(uint64_t tsc, uint64_t count) {
    return count ? tsc_to_us(tsc) / count : 0;
}

void sched_show(void) {
    struct cpu_sched_stats all[MAX_CPUS];
    thread_cpu_stats(all);
    for (int i = 0; i < cpu_count; i++) {
        const struct cpu_sched_stats *s = &all[i];
        struct cpu_recent recent;
        balance_recent(i, &recent);
        if (i > 0) kprintf("\n");
        kprintf("CPU %d\n", i);
        kprintf("  Utilisation:      %lu%% (%lu%% since the start)\n", recent.busy,
                percent(s->total_tsc - s->idle_tsc, s->total_tsc));
        kprintf("  Idle time:        %lu%% (%lu%% since the start)\n", 100 - recent.busy,
                100 - percent(s->total_tsc - s->idle_tsc, s->total_tsc));
        if (s->reserved) kprintf("  Reserved:         %u%%\n", s->reserved);
        kprintf("  Running:          %d\n", s->running);
        kprintf("  Ready:            %d\n", s->ready);
        kprintf("  Sleeping:         %d\n", s->sleeping);
        kprintf("  Blocked:          %d\n", s->blocked);
        kprintf("  Context switches: %lu (%lu a second, %lu pre-empted)\n", s->switches, recent.switches,
                s->preempted);
        kprintf("  Wait for the CPU: %lu us on average, %lu us at most (%lu us in the last second)\n",
                average_us(s->wait_tsc, s->waits), tsc_to_us(s->worst_wait_tsc), recent.worst_wait_us);
    }
}

void sched_show_stat(void) {
    struct cpu_sched_stats all[MAX_CPUS];
    thread_cpu_stats(all);
    for (int i = 0; i < cpu_count; i++) {
        const struct cpu_sched_stats *s = &all[i];
        struct cpu_recent recent;
        balance_recent(i, &recent);
        kprintf("cpu%d idle %lu\n", i, tsc_to_us(s->idle_tsc));
        kprintf("cpu%d total %lu\n", i, tsc_to_us(s->total_tsc));
        kprintf("cpu%d busy_percent %lu\n", i, recent.busy);
        kprintf("cpu%d reserved_percent %u\n", i, s->reserved);
        kprintf("cpu%d running %d\n", i, s->running);
        kprintf("cpu%d ready %d\n", i, s->ready);
        kprintf("cpu%d sleeping %d\n", i, s->sleeping);
        kprintf("cpu%d blocked %d\n", i, s->blocked);
        kprintf("cpu%d switches %lu\n", i, s->switches);
        kprintf("cpu%d preempted %lu\n", i, s->preempted);
        kprintf("cpu%d waits %lu\n", i, s->waits);
        kprintf("cpu%d wait_us %lu\n", i, tsc_to_us(s->wait_tsc));
        kprintf("cpu%d worst_wait_us %lu\n", i, tsc_to_us(s->worst_wait_tsc));
        kprintf("cpu%d recent_worst_wait_us %lu\n", i, recent.worst_wait_us);
    }
}
