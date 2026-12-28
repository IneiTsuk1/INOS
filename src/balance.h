#pragma once
#include <stdbool.h>
#include <stdint.h>

/* An interrupt balancer (step 43), like Linux's irqbalance: once a second
   it looks at how often each interrupt came and how busy each CPU was,
   and moves interrupts away from busy CPUs and apart from each other. */

/* Start the balancer's kernel thread. It starts switched off. */
void balance_init(void);

/* Switch it on or off, and say whether it is on. */
void balance_set(bool on);
bool balance_on(void);

/* What one CPU did in the last whole second, measured once a second. */
struct cpu_recent {
    uint64_t busy;              /* percent of the time it was not idle */
    uint64_t switches;          /* times it went to another thread */
    uint64_t worst_wait_us;     /* the longest a ready thread waited for it */
};
void balance_recent(int cpu, struct cpu_recent *out);

/* Print every interrupt source, its rate and its CPU, and each CPU's load. */
void balance_show(void);
