#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "idt.h"

struct nmi_frame;

/* The end of the kernel, when it cannot go on: it stops the other CPUs, says
   on the serial port and the screen what happened, and halts. (With
   "selftest" on the command line it ends QEMU, as a failed test.)

   It trusts nothing that may be what broke. It takes no locks, allocates
   nothing, runs on a stack of its own and does not go through kprintf; it
   finds out which CPU it is on without GS; and it checks pointers in the
   page tables before it follows them. If a part of the report faults all the
   same, that part is left out and the next one begins.

   Use it for what must not happen and leaves nothing to go on with. An error
   that a caller can handle is a return value, and a program's mistake ends
   that program only. */

/* The registers in the report are the caller's. */
__attribute__((noreturn, format(printf, 1, 2))) void panic(const char *format, ...);

/* The same for code that an exception stopped, with these registers. */
__attribute__((noreturn, format(printf, 2, 3)))
void panic_with(const struct interrupt_frame *frame, const char *format, ...);

/* The same, with the reason made from the exception itself. `cr2` is the
   address a page fault was about. */
__attribute__((noreturn)) void panic_exception(const struct interrupt_frame *frame, uint64_t cr2);

/* Has some CPU panicked? */
bool panic_started(void);

/* From the NMI handler, once one has: note what this CPU was doing, and stop
   it for good. Returns only on a CPU that is panicking itself. */
void panic_stop_cpu(const struct nmi_frame *frame);

/* Does GS point at a CPU's struct cpu, as it must in the kernel? If not, even
   counting an interrupt would fault, over and over. */
bool panic_gs_valid(void);

/* For the panic command (panic_test.c): make two parts of the next report fault. */
void panic_break_report(void);
