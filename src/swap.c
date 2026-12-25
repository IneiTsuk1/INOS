#include "swap.h"
#include "heap.h"
#include "lock.h"
#include "memory.h"
#include "string.h"
#include "vfs.h"
#include "vmm.h"
#include "inos/errno.h"

static struct vfs_node file;        /* the swap file */
static char path_name[64];
static volatile bool enabled;
static uint64_t slots;              /* pages the file holds */
static uint8_t *refs;               /* users of each slot; 0 = free */
static uint64_t next_slot;          /* where to look for a free one first */
static uint64_t used, outs, ins, failed;

static struct lock swap_lock;       /* guards refs, next_slot, used */
LOCK_STATS(swap, &swap_lock, "swap slots");

#define MAX_SWAP_MIB 1024

static uint64_t entry_for(uint64_t slot) {
    return (slot << 12) | PTE_SWAP;
}

static uint64_t slot_of(uint64_t entry) {
    return (entry & PTE_ADDRESS) >> 12;
}

int swap_enable(const char *path, uint64_t mib) {
    if (enabled) return -EBUSY;
    if (mib == 0 || mib > MAX_SWAP_MIB) return -EINVAL;
    size_t length = strlen(path);
    if (length >= sizeof(path_name)) return -ENAMETOOLONG;
    struct vfs_node node;
    if (!vfs_find(path, &node) && !vfs_create(path, false, &node)) return -ENOENT;
    if (node.is_directory) return -EISDIR;
    /* Give it its full size now, so that writing a page out later never
       needs the file system to find room (it may need memory to do so,
       and memory is what we are short of then). */
    uint64_t size = mib << 20;
    if (node.size < size) {
        uint8_t *zero = kmalloc(PAGE_SIZE * 16);
        if (zero == NULL) return -ENOMEM;
        memset(zero, 0, PAGE_SIZE * 16);
        for (uint64_t at = node.size & ~(uint64_t)(PAGE_SIZE - 1); at < size; at += PAGE_SIZE * 16) {
            uint64_t n = size - at < PAGE_SIZE * 16 ? size - at : PAGE_SIZE * 16;
            if (vfs_write(&node, at, zero, n) != (int64_t)n) {
                kfree(zero);
                return -ENOSPC;
            }
        }
        kfree(zero);
    }
    uint8_t *counts = kmalloc(size / PAGE_SIZE);
    if (counts == NULL) return -ENOMEM;
    memset(counts, 0, size / PAGE_SIZE);
    memcpy(path_name, path, length + 1);
    file = node;
    vfs_hold(&file);                    /* its file system stays mounted */
    refs = counts;
    slots = size / PAGE_SIZE;
    __atomic_store_n(&enabled, true, __ATOMIC_RELEASE);
    return 0;
}

bool swap_enabled(void) {
    return __atomic_load_n(&enabled, __ATOMIC_ACQUIRE);
}

bool swap_has_room(void) {
    return swap_enabled() && __atomic_load_n(&used, __ATOMIC_RELAXED) < slots;
}

const char *swap_path(void) {
    return enabled ? path_name : NULL;
}

uint64_t swap_write(const void *page) {
    if (!swap_enabled()) return 0;
    lock_acquire(&swap_lock);
    uint64_t slot = slots;
    for (uint64_t i = 0; i < slots && used < slots; i++) {
        uint64_t s = (next_slot + i) % slots;
        if (refs[s] == 0) {
            slot = s;
            break;
        }
    }
    if (slot < slots) {
        refs[slot] = 1;
        used++;
        next_slot = (slot + 1) % slots;
    }
    lock_release(&swap_lock);
    if (slot == slots) {
        __atomic_add_fetch(&failed, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (vfs_write(&file, slot * PAGE_SIZE, page, PAGE_SIZE) != PAGE_SIZE) {
        swap_slot_put(entry_for(slot));
        __atomic_add_fetch(&failed, 1, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_add_fetch(&outs, 1, __ATOMIC_RELAXED);
    return entry_for(slot);
}

bool swap_read(uint64_t entry, void *page) {
    uint64_t slot = slot_of(entry);
    if (slot >= slots) return false;
    if (vfs_read(&file, slot * PAGE_SIZE, page, PAGE_SIZE) != PAGE_SIZE) return false;
    __atomic_add_fetch(&ins, 1, __ATOMIC_RELAXED);
    return true;
}

void swap_slot_dup(uint64_t entry) {
    uint64_t slot = slot_of(entry);
    lock_acquire(&swap_lock);
    /* A slot shared by more processes than a byte counts: cannot happen
       with fork's limits here, but never wrap to 0 (it would be freed
       under the others). */
    if (slot < slots && refs[slot] > 0 && refs[slot] < 255) refs[slot]++;
    lock_release(&swap_lock);
}

void swap_slot_put(uint64_t entry) {
    uint64_t slot = slot_of(entry);
    lock_acquire(&swap_lock);
    if (slot < slots && refs[slot] > 0 && refs[slot] < 255 && --refs[slot] == 0) used--;
    lock_release(&swap_lock);
}

void swap_get_stats(struct swap_stats *out) {
    lock_acquire(&swap_lock);
    out->slots = slots;
    out->used = used;
    lock_release(&swap_lock);
    out->outs = outs;
    out->ins = ins;
    out->failed = failed;
}
