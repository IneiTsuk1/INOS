#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Non-maskable interrupts (step 45). */

/* True if the CPUs have FSGSBASE and the kernel switched it on. */
extern bool fsgsbase_on;

/* On every CPU, after gdt_load and idt_load: switch FSGSBASE on if the
   CPU has it (CPUID leaf 7, EBX bit 0) and `use` is true. */
void fsgsbase_init_cpu(bool use);

/* Send an NMI to every other CPU and print where each one was. With
   `hang`, first make one CPU spin with interrupts off. */
void nmi_report_all(bool hang);

/* nmi nested: make one CPU's NMI handler take an exception, then send it a
   second NMI while it is still running. With `safe` false, the exception
   returns with iretq, as an ordinary one does. */
void nmi_nested_test(bool safe);

/* On every CPU: switch machine checks on (CR4.MCE) and enable every
   error-reporting bank. */
void mce_init_cpu(void);

/* Print each CPU's NMI, debug exception and machine check counts. */
void traps_report(void);
