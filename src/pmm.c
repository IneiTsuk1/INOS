#include <stdbool.h>
#include "pmm.h"
#include "memory.h"
#include "string.h"
#include "print.h"
#include "lock.h"

/* One bit per 4 KiB frame of physical memory: 1 = in use, 0 = free. */
static uint8_t *bitmap;
static uint64_t total_frames;   /* how many frames the bitmap describes */
static uint64_t free_frames;    /* how many of them are free right now  */
static uint64_t next_hint;      /* where to start looking for a free one */
static struct lock pmm_lock;    /* two CPUs must not take the same frame */

static void set_used(uint64_t frame) { bitmap[frame / 8] |= (uint8_t)(1 << (frame % 8)); }
static void set_free(uint64_t frame) { bitmap[frame / 8] &= (uint8_t)~(1 << (frame % 8)); }
static bool is_used(uint64_t frame)  { return bitmap[frame / 8] & (1 << (frame % 8)); }

void pmm_init(struct limine_memmap_response *memmap) {
    /* 1. Find the highest address of usable RAM: that decides the bitmap's size. */
    uint64_t highest = 0;
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && e->base + e->length > highest) {
            highest = e->base + e->length;
        }
    }
    total_frames = highest / PAGE_SIZE;
    uint64_t bitmap_bytes = (total_frames + 7) / 8;

    /* 2. Find a usable region big enough to hold the bitmap itself. */
    uint64_t bitmap_phys = 0;
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && e->length >= bitmap_bytes) {
            bitmap_phys = e->base;
            break;
        }
    }
    if (bitmap_phys == 0) {
        kprintf("PMM: no room for the bitmap!\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    bitmap = phys_to_virt(bitmap_phys);

    /* 3. Start with every frame marked used... */
    memset(bitmap, 0xFF, bitmap_bytes);

    /* 4. ...then mark the frames in usable regions free. */
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE) continue;
        for (uint64_t addr = e->base; addr < e->base + e->length; addr += PAGE_SIZE) {
            set_free(addr / PAGE_SIZE);
            free_frames++;
        }
    }

    /* 5. The bitmap is stored in usable RAM too: protect its own frames. */
    for (uint64_t addr = bitmap_phys; addr < bitmap_phys + bitmap_bytes; addr += PAGE_SIZE) {
        set_used(addr / PAGE_SIZE);
        free_frames--;
    }

    /* 6. Never hand out frame 0, so that 0 can mean "no memory". */
    if (!is_used(0)) {
        set_used(0);
        free_frames--;
    }

    kprintf("PMM: %lu frames free (%lu MiB), bitmap is %lu bytes\n",
            free_frames, free_frames * PAGE_SIZE / (1024 * 1024), bitmap_bytes);
}

uint64_t pmm_alloc(void) {
    lock_acquire(&pmm_lock);
    for (uint64_t n = 0; n < total_frames; n++) {
        uint64_t frame = (next_hint + n) % total_frames;
        if (!is_used(frame)) {
            set_used(frame);
            free_frames--;
            next_hint = frame + 1;
            lock_release(&pmm_lock);
            return frame * PAGE_SIZE;
        }
    }
    lock_release(&pmm_lock);
    return 0;   /* out of memory */
}

void pmm_free(uint64_t phys) {
    uint64_t frame = phys / PAGE_SIZE;
    lock_acquire(&pmm_lock);
    bool bad = phys == 0 || frame >= total_frames || !is_used(frame);
    if (!bad) {
        set_free(frame);
        free_frames++;
        if (frame < next_hint) next_hint = frame;
    }
    lock_release(&pmm_lock);
    if (bad) kprintf("PMM: bad free of %p\n", (void *)phys);
}

uint64_t pmm_free_frames(void) {
    return free_frames;
}
