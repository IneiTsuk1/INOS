#pragma once
#include <stdint.h>

/* Selectors: the byte offset of each entry in the GDT. */
#define KERNEL_CODE 0x08
#define KERNEL_DATA 0x10
#define USER_DATA   0x18
#define USER_CODE   0x20
#define TSS_SELECTOR 0x28

/* The task state segment. In 64-bit mode it only holds stack pointers.
   Every CPU needs its own (step 32): each one switches to its own stack
   when an interrupt arrives in user mode. */
struct __attribute__((packed)) tss {
    uint32_t reserved0;
    uint64_t rsp[3];        /* stacks for entering ring 0, 1, 2 from user mode */
    uint64_t reserved1;
    uint64_t ist[7];        /* interrupt stack table: known-good stacks       */
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb_offset;   /* no I/O permission map: point past the end     */
};
_Static_assert(sizeof(struct tss) == 104, "the TSS must be 104 bytes");

struct cpu;

/* Fill in this CPU's own GDT and TSS, and load them. Each CPU calls it
   once, for itself. */
void gdt_load(struct cpu *cpu);

/* Set the stack the CPU we are running on switches to when an interrupt
   arrives in user mode. */
void tss_set_rsp0(uint64_t stack_top);
