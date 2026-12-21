#pragma once
#include <stdbool.h>

/* An interrupt balancer (step 43), like Linux's irqbalance: once a second
   it looks at how often each interrupt came and how busy each CPU was,
   and moves interrupts away from busy CPUs and apart from each other. */

/* Start the balancer's kernel thread. It starts switched off. */
void balance_init(void);

/* Switch it on or off, and say whether it is on. */
void balance_set(bool on);
bool balance_on(void);

/* Print every interrupt source, its rate and its CPU, and each CPU's load. */
void balance_show(void);
