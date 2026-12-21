#include <stddef.h>
#include "kstack.h"
#include "lock.h"
#include "memory.h"
#include "vmm.h"
#include "pmm.h"
#include "tlb.h"

/* The stacks' part of the kernel's address space, away from the heap
   (0xffffc00000000000) and the TLB demo page (0xffffd00000000000). */
#define KSTACK_AREA 0xffffe00000000000ull
#define SLOT_SIZE   (PAGE_SIZE + KSTACK_SIZE)   /* the guard page, then the stack */
#define MAX_STACKS  1024

/* Slot n: the guard page at KSTACK_AREA + n * SLOT_SIZE, never mapped,
   and the stack in the 4 pages above it. Below the guard is the end of
   the stack before it, but a stack grows down, so running off its
   bottom always lands in its own guard page first. */
static bool in_use[MAX_STACKS];

/* Guards in_use, and the page tables of this area: vmm_map may add a
   page table, and two CPUs must not both add the same one. */
static struct lock kstack_lock;
LOCK_STATS(kstack, &kstack_lock, "kernel stacks");

static uint64_t slot_stack(int n) {
    return KSTACK_AREA + (uint64_t)n * SLOT_SIZE + PAGE_SIZE;
}

/* Unmap the first `pages` pages of the stack in slot n, give their frames
   back, and free the slot. */
static void release(int n, uint64_t pages) {
    uint64_t stack = slot_stack(n);
    uint64_t frames[KSTACK_SIZE / PAGE_SIZE];
    lock_acquire(&kstack_lock);
    for (uint64_t i = 0; i < pages; i++) frames[i] = vmm_unmap(stack + i * PAGE_SIZE);
    lock_release(&kstack_lock);
    /* Every CPU must forget the old mappings before the frames, or the
       slot, can be used again (step 38). */
    tlb_shootdown(stack, stack + pages * PAGE_SIZE);
    for (uint64_t i = 0; i < pages; i++) pmm_free_page(frames[i]);
    lock_acquire(&kstack_lock);
    in_use[n] = false;
    lock_release(&kstack_lock);
}

void *kstack_alloc(void) {
    lock_acquire(&kstack_lock);
    int n = -1;
    for (int i = 0; i < MAX_STACKS; i++) {
        if (!in_use[i]) {
            in_use[i] = true;
            n = i;
            break;
        }
    }
    uint64_t mapped = 0;
    if (n >= 0) {
        uint64_t stack = slot_stack(n);
        for (; mapped < KSTACK_SIZE / PAGE_SIZE; mapped++) {
            uint64_t frame = pmm_alloc_page();
            if (frame == 0) break;              /* out of memory */
            if (!vmm_map(stack + mapped * PAGE_SIZE, frame, PTE_WRITABLE | PTE_NO_EXECUTE)) {
                pmm_free_page(frame);
                break;
            }
        }
    }
    lock_release(&kstack_lock);
    if (n < 0) return NULL;                     /* every slot is in use */
    if (mapped < KSTACK_SIZE / PAGE_SIZE) {     /* undo the part we mapped */
        release(n, mapped);
        return NULL;
    }
    return (void *)slot_stack(n);
}

void kstack_free(void *stack) {
    if (stack == NULL) return;
    release(((uint64_t)stack - KSTACK_AREA) / SLOT_SIZE, KSTACK_SIZE / PAGE_SIZE);
}

bool kstack_is_guard(uint64_t address) {
    if (address < KSTACK_AREA || address >= KSTACK_AREA + (uint64_t)MAX_STACKS * SLOT_SIZE) {
        return false;
    }
    return (address - KSTACK_AREA) % SLOT_SIZE < PAGE_SIZE;
}
