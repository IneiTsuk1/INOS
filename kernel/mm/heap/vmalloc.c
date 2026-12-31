#include <stdint.h>
#include <stdbool.h>
#include "heap.h"
#include "heap_internal.h"
#include "heapdebug.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "lock.h"
#include "tlb.h"

/* ---- Big allocations: whole pages ------------------------------------------

   Above 1 KiB, kmalloc no longer uses the first-fit heap (a global lock, a
   walk of every block, and holes that never quite fit the next request).

   Up to one page: a whole frame from the PMM, reached through the HHDM.
   Its address is page aligned, which a slab object never is (each slab
   page starts with its header), so kfree tells the two apart by that.

   Bigger: vmalloc. Frames need not be contiguous: they are mapped one by
   one into a region of the kernel's address space kept for this, with an
   unmapped guard page after each allocation, so an overrun faults instead
   of corrupting the next one. Two bitmaps describe the region: which
   pages are taken (guards included), and which page ends an allocation. */

static uint64_t vm_used[VMALLOC_PAGES / 64];
static uint64_t vm_last[VMALLOC_PAGES / 64];
static uint64_t vm_hint;                            /* where the next search starts */
static uint64_t vm_areas, vm_pages, page_allocs;    /* now in use */
static struct lock vmalloc_lock;
LOCK_STATS(vmalloc, &vmalloc_lock, "vmalloc");

static bool bit_get(const uint64_t *map, uint64_t i) { return map[i / 64] & (1ull << (i % 64)); }
static void bit_set(uint64_t *map, uint64_t i)       { map[i / 64] |= 1ull << (i % 64); }
static void bit_clear(uint64_t *map, uint64_t i)     { map[i / 64] &= ~(1ull << (i % 64)); }

/* Find `n` free pages in a row (first fit from the hint, then from the
   start) and mark them taken, the last one as an end. With the lock. */
static bool vm_reserve(uint64_t n, uint64_t *out) {
    for (int pass = 0; pass < 2; pass++) {
        uint64_t i = pass == 0 ? vm_hint : 0;
        uint64_t stop = pass == 0 ? VMALLOC_PAGES : vm_hint;
        while (i + n <= VMALLOC_PAGES && i < stop) {
            uint64_t run = 0;
            while (run < n && !bit_get(vm_used, i + run)) run++;
            if (run == n) {
                for (uint64_t k = 0; k < n; k++) bit_set(vm_used, i + k);
                bit_set(vm_last, i + n - 1);
                vm_hint = i + n;
                *out = i;
                return true;
            }
            i += run + 1;
        }
    }
    return false;
}

static void vm_release(uint64_t first) {
    uint64_t i = first;
    for (;;) {
        bool last = bit_get(vm_last, i);
        bit_clear(vm_used, i);
        bit_clear(vm_last, i);
        if (last) break;
        i++;
    }
    if (first < vm_hint) vm_hint = first;
}

/* In debug mode the addresses of the last areas that were freed stay
   unused for a while (their memory does not): a pointer that is used too
   late then hits an unmapped page, not somebody else's new area. */
#define VM_RESTING 64
static uint64_t vm_resting[VM_RESTING];             /* first page + 1; 0: none */
static int vm_resting_next;

/* With the lock. */
static void vm_retire(uint64_t first) {
    if (heapdebug_on) {
        uint64_t oldest = vm_resting[vm_resting_next];
        vm_resting[vm_resting_next] = first + 1;
        vm_resting_next = (vm_resting_next + 1) % VM_RESTING;
        if (oldest == 0) return;
        first = oldest - 1;
    }
    vm_release(first);
}

static void vm_wake_all(void) {
    for (int i = 0; i < VM_RESTING; i++) {
        if (vm_resting[i]) vm_release(vm_resting[i] - 1);
        vm_resting[i] = 0;
    }
}

void *pages_alloc(size_t size) {
    if (size == 0 || size > (VMALLOC_PAGES - 1) * PAGE_SIZE) return NULL;
    uint64_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t first;
    lock_acquire(&vmalloc_lock);
    bool ok = vm_reserve(pages + 1, &first);         /* + the guard page */
    if (!ok && heapdebug_on) {
        vm_wake_all();
        ok = vm_reserve(pages + 1, &first);
    }
    lock_release(&vmalloc_lock);
    if (!ok) return NULL;
    uint64_t start = VMALLOC_START + first * PAGE_SIZE;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t frame = pmm_alloc_page_for(PAGE_HEAP);
        /* vmm_map may add a page table; the region's PDPT entries are
           shared by every CPU, so two adding at once would race: lock. */
        lock_acquire(&vmalloc_lock);
        bool mapped = frame && vmm_map(start + i * PAGE_SIZE, frame, PTE_WRITABLE | PTE_NO_EXECUTE);
        lock_release(&vmalloc_lock);
        if (!mapped) {
            if (frame) pmm_free_page(frame);
            /* Undo: nobody has seen these addresses, but this CPU mapped them. */
            for (uint64_t k = 0; k < i; k++) pmm_free_page(vmm_unmap(start + k * PAGE_SIZE));
            lock_acquire(&vmalloc_lock);
            vm_release(first);
            lock_release(&vmalloc_lock);
            return NULL;
        }
    }
    __atomic_add_fetch(&vm_areas, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&vm_pages, pages, __ATOMIC_RELAXED);
    return (void *)start;
}

void pages_free(void *pointer, uint64_t caller) {
    uint64_t a = (uint64_t)pointer;
    uint64_t first = (a - VMALLOC_START) / PAGE_SIZE;
    /* With the lock: the area before this one may be taken or given back right
       now, and half of that would look like a pointer into its middle. */
    lock_acquire(&vmalloc_lock);
    bool ok = is_vmalloc(pointer) && (a & (PAGE_SIZE - 1)) == 0 && bit_get(vm_used, first) &&
              (first == 0 || !bit_get(vm_used, first - 1) || bit_get(vm_last, first - 1));
    lock_release(&vmalloc_lock);
    if (!ok) {
        heap_bad_free(HEAP_INVALID_FREE, pointer, caller);
        return;
    }
    /* The pages up to the guard (the end bit is on the guard page). */
    uint64_t pages = 0;
    while (!bit_get(vm_last, first + pages)) pages++;
    uint64_t frames[64];
    for (uint64_t done = 0; done < pages;) {
        uint64_t n = pages - done < 64 ? pages - done : 64;
        uint64_t from = a + done * PAGE_SIZE;
        for (uint64_t k = 0; k < n; k++) frames[k] = vmm_unmap(from + k * PAGE_SIZE);
        tlb_shootdown(from, from + n * PAGE_SIZE);   /* before the frames are reused */
        for (uint64_t k = 0; k < n; k++) pmm_free_page(frames[k]);
        done += n;
    }
    lock_acquire(&vmalloc_lock);
    vm_retire(first);
    lock_release(&vmalloc_lock);
    __atomic_sub_fetch(&vm_areas, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&vm_pages, pages, __ATOMIC_RELAXED);
}

void *page_alloc_one(void) {
    uint64_t frame = pmm_alloc_page_for(PAGE_HEAP);
    if (frame == 0) return NULL;
    __atomic_add_fetch(&page_allocs, 1, __ATOMIC_RELAXED);
    return phys_to_virt(frame);
}

void page_free_one(void *pointer) {
    __atomic_sub_fetch(&page_allocs, 1, __ATOMIC_RELAXED);
    pmm_free_page((uint64_t)pointer - hhdm_offset);
}

void vmalloc_stats(uint64_t *areas, uint64_t *pages, uint64_t *whole_pages) {
    *areas = __atomic_load_n(&vm_areas, __ATOMIC_RELAXED);
    *pages = __atomic_load_n(&vm_pages, __ATOMIC_RELAXED);
    *whole_pages = __atomic_load_n(&page_allocs, __ATOMIC_RELAXED);
}
