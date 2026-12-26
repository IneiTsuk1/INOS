#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Stack traces: which functions called each other to get to a place in the
   kernel, named with ksyms.c.

   The kernel is built with frame pointers (Makefile), so RBP points at the
   caller's saved RBP, with the return address above it, and so on up to where
   the thread began. Interrupts and system calls break that chain; the walk
   knows the entry stubs, and goes on with the registers they saved.

   Taking one uses no memory and no locks, and checks each address before it
   reads there (vmm_readable): it can be done in an NMI, or in a panic. */

#define BACKTRACE_MAX 24

enum trace_kind {
    TRACE_HERE,             /* where the code was: this very instruction         */
    TRACE_RETURN,           /* where a call returns to                           */
    TRACE_INTERRUPTED,      /* an interrupt or exception, `vector`, came here    */
    TRACE_USER,             /* the same, in a program: the walk ends             */
    TRACE_SYSCALL,          /* a program's system call, number `vector`: it ends */
};

struct trace_line {
    uint64_t address;
    uint32_t repeats;       /* so many more times in a row: it called itself */
    uint16_t vector;
    uint8_t kind;           /* enum trace_kind */
};

struct backtrace {
    int count;
    bool more;              /* there was no room for the rest */
    struct trace_line lines[BACKTRACE_MAX];
};

/* The trace of code that was stopped with these registers. */
void backtrace_from(struct backtrace *b, uint64_t rip, uint64_t rsp, uint64_t rbp);

/* The same from inside a function: `returns_to` is where it goes back to, and
   `rbp` its caller's. */
void backtrace_from_call(struct backtrace *b, uint64_t returns_to, uint64_t rbp);

/* Of the caller. */
void backtrace_here(struct backtrace *b);

/* Print it, a line for each function, with kprintf, kprintf_error or
   whatever else takes the same arguments. */
typedef void (*trace_printer)(const char *format, ...);
void backtrace_print(const struct backtrace *b, trace_printer print);

/* Without names, for a panic whose names turned out to be broken. */
void backtrace_print_plain(const struct backtrace *b, trace_printer print);
