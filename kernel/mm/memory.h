#pragma once
#include <stdint.h>

#define PAGE_SIZE 4096

/* Where the higher half direct map starts: physical address p can be
   reached at virtual address p + hhdm_offset. Set once in kmain. */
extern uint64_t hhdm_offset;

static inline void *phys_to_virt(uint64_t phys) {
    return (void *)(phys + hhdm_offset);
}

/* The kernel's part of the address space, besides the direct map and the
   kernel itself. A new area also needs a line in mapping.c's table, or
   nothing can be mapped there. */
#define KERNEL_HEAP_START 0xffffc00000000000ull     /* firstfit.c's blocks */
#define KERNEL_HEAP_END   (KERNEL_HEAP_START + 64ull * 1024 * 1024)
#define VMALLOC_START     0xffffc80000000000ull     /* vmalloc.c's big allocations */
#define VMALLOC_END       (VMALLOC_START + 1024ull * 1024 * 1024)
#define TLB_DEMO_PAGE     0xffffd00000000000ull     /* the tlbdemo command's */
#define KSTACK_AREA       0xffffe00000000000ull     /* kernel stacks (kstack.h) */

/* Round down / up to a whole number of pages. */
static inline uint64_t align_down(uint64_t value) { return value & ~(uint64_t)(PAGE_SIZE - 1); }
static inline uint64_t align_up(uint64_t value)   { return align_down(value + PAGE_SIZE - 1); }
