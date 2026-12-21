#include "mmap.h"
#include "heap.h"
#include "memory.h"
#include "pmm.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "tlb.h"
#include "user.h"
#include "vfs.h"
#include "vmm.h"

/* An mmap region: [start, end), and the file it shows, if any. */
struct vm_area {
    uint64_t start, end;
    uint64_t flags;
    bool has_file;
    struct vfs_node file;
    uint64_t offset;                /* the file offset at `start` */
    struct vm_area *next;
};

/* mmap regions go here, upward, when the program names no address. */
#define MMAP_BASE 0x0000100000000000ull           /* 16 TiB */
#define MMAP_END  (USER_STACK_LOWEST - USER_STACK_SIZE)

static struct vm_area *find_area(struct thread *t, uint64_t address) {
    for (struct vm_area *a = t->areas; a; a = a->next) {
        if (address >= a->start && address < a->end) return a;
    }
    return NULL;
}

/* Map one page for a region, filled from `a`'s file or zeroed. */
static bool map_page(struct thread *t, uint64_t page, uint64_t flags, struct vm_area *a) {
    uint64_t frame = pmm_alloc();
    if (frame == 0) return false;
    uint8_t *data = phys_to_virt(frame);
    memset(data, 0, PAGE_SIZE);
    if (a && a->has_file) {
        uint64_t at = a->offset + (page - a->start);
        if (at < a->file.size) vfs_read(&a->file, at, data, PAGE_SIZE);   /* the rest stays 0 */
    }
    vmm_map_user(t->address_space, page, frame, flags | PTE_USER);
    t->page_faults++;
    return true;
}

/* What `address` is promised as: its flags, or 0 if nothing. */
static uint64_t promised(struct thread *t, uint64_t address, struct vm_area **area) {
    *area = NULL;
    if (address >= USER_HEAP_START && address < USER_HEAP_START + t->heap_pages * PAGE_SIZE) {
        return PTE_WRITABLE | PTE_NO_EXECUTE;
    }
    /* The stack: USER_STACK_SIZE below its top, though only its top page
       is there when the program starts. */
    if (address < t->user_stack_top && address >= t->user_stack_top - USER_STACK_SIZE) {
        return PTE_WRITABLE | PTE_NO_EXECUTE;
    }
    struct vm_area *a = find_area(t, address);
    if (a == NULL) return 0;
    *area = a;
    return (a->flags & MMAP_WRITE ? PTE_WRITABLE : 0) | PTE_NO_EXECUTE;
}

bool vm_fault(uint64_t address, bool write) {
    struct thread *t = thread_current();
    if (t->address_space == 0 || address >= USER_SPACE_END) return false;
    uint64_t page = address & ~(uint64_t)(PAGE_SIZE - 1);
    struct vm_area *a;
    uint64_t flags = promised(t, page, &a);
    if (flags == 0 || (write && !(flags & PTE_WRITABLE))) return false;
    if (vmm_translate_user(t->address_space, page)) return false;   /* there: a real fault */
    return map_page(t, page, flags, a);
}

bool vm_populate(uint64_t address, bool write) {
    return vm_fault(address, write);
}

static bool overlaps(struct thread *t, uint64_t start, uint64_t end) {
    for (struct vm_area *a = t->areas; a; a = a->next) {
        if (start < a->end && a->start < end) return true;
    }
    return false;
}

int64_t vm_mmap(uint64_t address, uint64_t length, uint64_t flags, int64_t fd) {
    struct thread *t = thread_current();
    if (length == 0 || length > (1ull << 40) || (address & (PAGE_SIZE - 1)) ||
        (flags & ~(uint64_t)(MMAP_WRITE | MMAP_POPULATE))) {
        return -1;
    }
    length = (length + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    struct vm_area *a = kmalloc(sizeof(*a));
    if (a == NULL) return -1;
    memset(a, 0, sizeof(*a));
    if (fd >= 0 && !syscall_file_node((int)fd, &a->file)) {
        kfree(a);
        return -1;
    }
    a->has_file = fd >= 0;
    if (address == 0) {
        /* The next free place above MMAP_BASE (regions are never reused
           below the high-water mark: simple, and there is room). */
        if (t->mmap_next < MMAP_BASE) t->mmap_next = MMAP_BASE;
        address = t->mmap_next;
        t->mmap_next += length + PAGE_SIZE;       /* a gap page between regions */
    }
    if (address < MMAP_BASE || address + length > MMAP_END || overlaps(t, address, address + length)) {
        kfree(a);
        return -1;
    }
    a->start = address;
    a->end = address + length;
    a->flags = flags & MMAP_WRITE;
    a->next = t->areas;
    t->areas = a;
    if (flags & MMAP_POPULATE) {
        uint64_t pte = (a->flags & MMAP_WRITE ? PTE_WRITABLE : 0) | PTE_NO_EXECUTE;
        for (uint64_t page = a->start; page < a->end; page += PAGE_SIZE) {
            if (!map_page(t, page, pte, a)) break;    /* the rest come on demand */
            t->page_faults--;                         /* not a fault: asked for */
        }
    }
    return (int64_t)address;
}

/* Unmap the pages in [start, end) that are there, and free them once no
   TLB can reach them. In batches, to keep the kernel stack small. */
static void unmap_range(struct thread *t, uint64_t start, uint64_t end) {
    uint64_t frames[64];
    while (start < end) {
        uint64_t batch_start = start;
        int count = 0;
        for (; start < end && count < 64; start += PAGE_SIZE) {
            uint64_t frame = vmm_unmap_user(t->address_space, start);
            if (frame) frames[count++] = frame;
        }
        tlb_user_flush(t, batch_start, start);
        for (int i = 0; i < count; i++) pmm_free(frames[i]);
    }
}

int64_t vm_munmap(uint64_t address, uint64_t length) {
    struct thread *t = thread_current();
    if ((address & (PAGE_SIZE - 1)) || length == 0 || address + length < address) return -1;
    uint64_t end = (address + length + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    bool any = false;
    for (struct vm_area **link = &t->areas; *link;) {
        struct vm_area *a = *link;
        if (end <= a->start || address >= a->end) {
            link = &a->next;
            continue;
        }
        any = true;
        uint64_t cut_start = address > a->start ? address : a->start;
        uint64_t cut_end = end < a->end ? end : a->end;
        unmap_range(t, cut_start, cut_end);
        if (cut_start > a->start && cut_end < a->end) {     /* a hole: split in two */
            struct vm_area *tail = kmalloc(sizeof(*tail));
            if (tail == NULL) return -1;
            *tail = *a;
            tail->start = cut_end;
            tail->offset = a->offset + (cut_end - a->start);
            a->end = cut_start;
            a->next = tail;
            link = &tail->next;
        } else if (cut_start > a->start) {                   /* the end goes */
            a->end = cut_start;
            link = &a->next;
        } else if (cut_end < a->end) {                       /* the start goes */
            a->offset += cut_end - a->start;
            a->start = cut_end;
            link = &a->next;
        } else {                                             /* all of it */
            *link = a->next;
            kfree(a);
        }
    }
    return any ? 0 : -1;
}

int64_t vm_set_heap(uint64_t pages) {
    struct thread *t = thread_current();
    if (pages > USER_HEAP_MAX) return -1;
    if (pages < t->heap_pages) {
        unmap_range(t, USER_HEAP_START + pages * PAGE_SIZE,
                    USER_HEAP_START + t->heap_pages * PAGE_SIZE);
    }
    t->heap_pages = pages;
    return USER_HEAP_START;
}

void vm_forget(struct thread *t) {
    while (t->areas) {
        struct vm_area *a = t->areas;
        t->areas = a->next;
        kfree(a);
    }
    t->mmap_next = 0;
}

void user_exec_reset(struct thread *t) {
    vm_forget(t);                   /* the old address space, pages and all, is gone */
}

void vm_stats(struct vm_stats *out) {
    struct thread *t = thread_current();
    out->faults = t->page_faults;
    out->mapped_pages = 0;
    for (struct vm_area *a = t->areas; a; a = a->next) {
        for (uint64_t page = a->start; page < a->end; page += PAGE_SIZE) {
            if (vmm_translate_user(t->address_space, page)) out->mapped_pages++;
        }
    }
    out->free_pages = pmm_free_frames();
}
