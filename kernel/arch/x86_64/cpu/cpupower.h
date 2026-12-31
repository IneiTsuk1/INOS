#pragma once
#include <stdbool.h>
#include <stdint.h>

/* How fast the CPUs run, and how deep they sleep (docs/power.md). The faster a
   CPU runs, the more power it takes for the same work, so it should only do so
   when there is work. New Intel CPUs choose for themselves and only want to
   know what matters more, speed or power. For others a thread looks at how busy
   each CPU is, and chooses. In a virtual machine that is the host's business:
   nothing is changed there. */

enum cpupower_mode {
    CPUPOWER_PERFORMANCE,       /* always as fast as it goes                    */
    CPUPOWER_BALANCED,          /* fast when there is work: this is the default */
    CPUPOWER_SAVE,              /* slow, unless the CPU itself thinks otherwise */
    CPUPOWER_MODES
};

/* After the other CPUs have started. With "nocpupower" on the kernel's command
   line everything stays as the firmware left it. */
void cpupower_init(void);

/* False if this CPU has nothing that inos can set. */
bool cpupower_set_mode(enum cpupower_mode mode);
const char *cpupower_mode_name(enum cpupower_mode mode);

/* The machine sleeps (suspend.h): the lowest speed until it wakes up. */
void cpupower_sleep(bool asleep);

/* /proc/cpupower: a line NAME VALUE for each fact. */
void cpupower_show(void);

/* Read and write registers that no CPU has: true if the kernel lived on (for
   the self-test). */
bool cpupower_test_registers(void);

/* The hint for mwait that names the deepest idle state of this CPU, for when it
   sleeps for long; 0 (the lightest one) if its timer or its clock would stop there. */
uint32_t cpupower_deepest_idle(void);

/* ---- The parts, for the unit tests --------------------------------------- */

struct cpupower_ids {           /* what CPUID says */
    bool intel, amd;
    int family, model;
    uint32_t leaf6_eax, leaf6_ecx;
    bool speedstep, hw_pstate, virtual_machine;
};

/* Find out how this CPU's speed can be set. NULL if it can; else why not. */
const char *cpupower_find(const struct cpupower_ids *ids, uint64_t tsc_mhz);

/* The level for a CPU that was busy for `busy` percent of the time: the highest
   from 80 on, below that in proportion. */
int cpupower_level(int lowest, int highest, uint64_t busy);

/* What this CPU, number `cpu`, should do now. False if it refused. */
bool cpupower_write(int cpu, enum cpupower_mode mode, bool asleep, uint64_t busy);

/* Which of the idle states in CPUID leaf 5's EDX is the deepest, as a hint. */
uint32_t cpupower_idle_hint(uint32_t leaf5_edx);
