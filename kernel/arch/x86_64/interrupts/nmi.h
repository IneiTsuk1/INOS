#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "idt.h"

/* What the paranoid entries (nmi.asm) saved: the 15 registers they
   pushed, then the frame the CPU pushed. */
struct nmi_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t rip, cs, rflags, rsp, ss;
};

/* The same registers in the form that ordinary interrupts save them. */
void nmi_frame_convert(const struct nmi_frame *from, int vector, struct interrupt_frame *to);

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
   returns with iretq, as an ordinary one does. False if there is no second
   CPU for it. */
bool nmi_nested_test(bool safe);

/* On every CPU: switch machine checks on (CR4.MCE) and enable every
   error-reporting bank. */
/* A debug exception that came from a program (idt.c): only written down. */
struct interrupt_frame;
void debug_from_program(struct interrupt_frame *frame);

void mce_init_cpu(void);

/* The lockup watchdog. Every timer interrupt notes that interrupts got
   through to its CPU; watchdog_poll (from the timers, every 100 ms at
   most) looks for a CPU whose timer is running but has not got through
   for over a second: interrupts have been off there all that time. It
   asks that CPU what it is doing with an NMI, which gets through anyway,
   and prints where it was, named through ksyms. It needs some other CPU
   whose timer runs (or that takes the PIT's interrupt) to notice. */
void watchdog_poll(void);
/* The same while this CPU waits for others with a lock held: it may be the only
   one that looks, and wait for the very one that is stuck. A later
   watchdog_poll prints it. */
void watchdog_poll_quietly(void);
/* The watchdog keeps the timers of CPUs 0 and 1 running even when they
   are idle, so one of them is always there to notice the other. */
bool watchdog_needs_tick(int cpu);
void watchdog_enable(bool on);
bool watchdog_enabled(void);
/* Make a CPU spin with interrupts off for 1.5 s; true if it was reported. */
bool watchdog_test(void);

/* Print each CPU's NMI, debug exception and machine check counts. */
void traps_report(void);
