#pragma once
#include <stdint.h>

#define PAGE_SIZE 4096

/* Where the higher half direct map starts: physical address p can be
   reached at virtual address p + hhdm_offset. Set once in kmain. */
extern uint64_t hhdm_offset;

static inline void *phys_to_virt(uint64_t phys) {
    return (void *)(phys + hhdm_offset);
}

/* Round down / up to a whole number of pages. */
static inline uint64_t align_down(uint64_t value) { return value & ~(uint64_t)(PAGE_SIZE - 1); }
static inline uint64_t align_up(uint64_t value)   { return align_down(value + PAGE_SIZE - 1); }
