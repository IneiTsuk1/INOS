#include <stddef.h>
#include "kstack.h"
#include "lock.h"
#include "memory.h"
#include "string.h"
#include "vmm.h"
#include "pmm.h"
#include "tlb.h"

#define SLOT_SIZE   (PAGE_SIZE + KSTACK_SIZE)   /* the guard page, then the stack */
#define MAIN_GUARD  (KSTACK_AREA + (uint64_t)KSTACK_COUNT * SLOT_SIZE)   /* main's comes last */
#define MAIN_STACK  (MAIN_GUARD + PAGE_SIZE)

/* Slot n: the guard page at KSTACK_AREA + n * SLOT_SIZE, never mapped,
   and the stack in the 4 pages above it. Below the guard is the end of
   the stack before it, but a stack grows down, so running off its
   bottom always lands in its own guard page first. */
static struct slot {
    bool in_use;
    bool ready;                     /* all of it is mapped */
    char name[16];
} slots[KSTACK_COUNT];

/* Guards the slots, and the page tables of this area: vmm_map may add a
   page table, and two CPUs must not both add the same one. */
static struct lock kstack_lock;
LOCK_STATS(kstack, &kstack_lock, "kernel stacks");

static bool main_ready;
static int stacks;                              /* ready ones, main's too */
static uint64_t deepest;
static char deepest_name[16];

static uint64_t slot_stack(int n) {
    return KSTACK_AREA + (uint64_t)n * SLOT_SIZE + PAGE_SIZE;
}

/* How much of the stack was ever used: all from the lowest byte that is not
   zero. (A frame that never wrote to its end looks smaller than it is.) */
static uint64_t used_of(uint64_t stack, uint64_t size) {
    const volatile uint64_t *word = (const volatile uint64_t *)stack;
    uint64_t i = 0;
    while (i < size / 8 && word[i] == 0) i++;
    return size - i * 8;
}

/* With the lock held. */
static uint64_t measure(int n) {
    uint64_t used = used_of(slot_stack(n), KSTACK_SIZE);
    if (used > deepest) {
        deepest = used;
        memcpy(deepest_name, slots[n].name, sizeof(deepest_name));
    }
    return used;
}

/* Map `pages` zeroed pages at `stack`. Returns how many it could. With the
   lock held. */
static uint64_t map_pages(uint64_t stack, uint64_t pages) {
    uint64_t mapped = 0;
    for (; mapped < pages; mapped++) {
        uint64_t frame = pmm_alloc_page_for(PAGE_STACK);
        if (frame == 0) break;                  /* out of memory */
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        if (!vmm_map(stack + mapped * PAGE_SIZE, frame, PTE_WRITABLE | PTE_NO_EXECUTE)) {
            pmm_free_page(frame);
            break;
        }
    }
    return mapped;
}

/* Unmap the first `pages` pages of the stack in slot n, give their frames
   back, and free the slot. */
static void release(int n, uint64_t pages) {
    uint64_t stack = slot_stack(n);
    uint64_t frames[KSTACK_SIZE / PAGE_SIZE];
    lock_acquire(&kstack_lock);
    if (slots[n].ready) {
        measure(n);
        stacks--;
    }
    slots[n].ready = false;
    for (uint64_t i = 0; i < pages; i++) frames[i] = vmm_unmap(stack + i * PAGE_SIZE);
    lock_release(&kstack_lock);
    /* Every CPU must forget the old mappings before the frames, or the
       slot, can be used again (step 38). */
    tlb_shootdown(stack, stack + pages * PAGE_SIZE);
    for (uint64_t i = 0; i < pages; i++) pmm_free_page(frames[i]);
    lock_acquire(&kstack_lock);
    slots[n].in_use = false;
    lock_release(&kstack_lock);
}

void *kstack_alloc(const char *name) {
    lock_acquire(&kstack_lock);
    int n = 0;
    while (n < KSTACK_COUNT && slots[n].in_use) n++;
    if (n == KSTACK_COUNT) {
        lock_release(&kstack_lock);
        return NULL;
    }
    struct slot *s = &slots[n];
    size_t length = strlen(name);
    if (length > sizeof(s->name) - 1) length = sizeof(s->name) - 1;
    memset(s->name, 0, sizeof(s->name));
    memcpy(s->name, name, length);
    s->in_use = true;
    uint64_t mapped = map_pages(slot_stack(n), KSTACK_SIZE / PAGE_SIZE);
    s->ready = mapped == KSTACK_SIZE / PAGE_SIZE;
    if (s->ready) stacks++;
    bool ready = s->ready;
    lock_release(&kstack_lock);
    if (!ready) {                               /* undo the part we mapped */
        release(n, mapped);
        return NULL;
    }
    return (void *)slot_stack(n);
}

void kstack_free(void *stack) {
    if (stack == NULL) return;
    release((int)(((uint64_t)stack - KSTACK_AREA) / SLOT_SIZE), KSTACK_SIZE / PAGE_SIZE);
}

void *kstack_main(void) {
    lock_acquire(&kstack_lock);
    /* If only a part can be mapped it stays so: without memory for this, the
       kernel stops. */
    if (!main_ready && map_pages(MAIN_STACK, KSTACK_MAIN_SIZE / PAGE_SIZE) == KSTACK_MAIN_SIZE / PAGE_SIZE) {
        main_ready = true;
        stacks++;
    }
    lock_release(&kstack_lock);
    return main_ready ? (void *)MAIN_STACK : NULL;
}

void kstack_run_on(void *top, void (*function)(void)) {
    __asm__ volatile ("mov %0, %%rsp\n\t"
                      "xor %%ebp, %%ebp\n\t"        /* no caller frame (helps debuggers) */
                      "call *%1\n\t"
                      "ud2"
                      : : "a"(top), "c"(function) : "memory");      /* neither is rbp */
    __builtin_unreachable();
}

bool kstack_is_guard(uint64_t address) {
    if (address >= MAIN_GUARD && address < MAIN_STACK) return true;
    return address >= KSTACK_AREA && address < MAIN_GUARD && (address - KSTACK_AREA) % SLOT_SIZE < PAGE_SIZE;
}

bool kstack_guards(const void *stack, uint64_t address) {
    return stack != NULL && address < (uint64_t)stack && address >= (uint64_t)stack - PAGE_SIZE;
}

bool kstack_bounds(uint64_t address, uint64_t *low, uint64_t *high) {
    if (address < KSTACK_AREA || address >= KSTACK_AREA_END || kstack_is_guard(address)) return false;
    if (address >= MAIN_STACK) {
        *low = MAIN_STACK;
        *high = MAIN_STACK + KSTACK_MAIN_SIZE;
        return main_ready;
    }
    int n = (int)((address - KSTACK_AREA) / SLOT_SIZE);
    *low = slot_stack(n);
    *high = *low + KSTACK_SIZE;
    return __atomic_load_n(&slots[n].ready, __ATOMIC_ACQUIRE);
}

bool kstack_info(int index, struct kstack_info *out) {
    memset(out, 0, sizeof(*out));
    if (index < 0 || index > KSTACK_COUNT) return false;
    if (index == 0) {
        if (!main_ready) return false;
        memcpy(out->name, "main", 5);
        out->size = KSTACK_MAIN_SIZE;
        out->deepest = used_of(MAIN_STACK, KSTACK_MAIN_SIZE);
        return true;
    }
    /* With the lock, so that it cannot be unmapped while we look. */
    lock_acquire(&kstack_lock);
    bool ready = slots[index - 1].ready;
    if (ready) {
        memcpy(out->name, slots[index - 1].name, sizeof(out->name));
        out->size = KSTACK_SIZE;
        out->deepest = measure(index - 1);
    }
    lock_release(&kstack_lock);
    return ready;
}

void kstack_stats(int *count, uint64_t *deepest_out, char name[16]) {
    struct kstack_info info;
    for (int i = 1; i <= KSTACK_COUNT; i++) kstack_info(i, &info);      /* those in use now count too */
    lock_acquire(&kstack_lock);
    *count = stacks;
    *deepest_out = deepest;
    memcpy(name, deepest_name, sizeof(deepest_name));
    lock_release(&kstack_lock);
}
