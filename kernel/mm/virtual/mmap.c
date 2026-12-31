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
#include "random.h"
#include "shm.h"
#include "swap.h"
#include "trace.h"
#include "tsc.h"
#include "mapping.h"
#include "mutex.h"
#include "inos/abi.h"
#include "inos/errno.h"

/* A region: [start, end), and the file it shows, if any. Either an mmap
   region, or a segment of the program itself (an "image" region): then
   the bytes [seg_vaddr, seg_vaddr + seg_filesz) come from the file at
   `offset`, and the rest of its pages are zero (.bss). */
struct vm_area {
    uint64_t start, end;
    int prot;                       /* PROT_READ | PROT_WRITE | PROT_EXEC, or PROT_NONE */
    bool shared;                    /* MAP_SHARED: fork shares its pages, writable */
    bool read_only;                 /* an object from a descriptor that may not write: nor may
                                       mprotect allow it, ever */
    bool huge;                      /* MAP_HUGETLB / MADV_HUGEPAGE: 2 MiB pages where they fit */
    bool locked;                    /* mlock: its pages stay in RAM (never swapped) */
    struct mem_object *object;      /* MAP_SHARED of a file or shm object: its pages (shm.c) */
    bool has_file;
    bool image;
    struct vfs_node file;
    uint64_t offset;                /* mmap: the file offset at `start`; image: at seg_vaddr */
    uint64_t seg_vaddr, seg_filesz; /* image only */
    struct vm_area *next;
};

/* Load programs page by page as they run (true), or every page at start. */
static bool lazy_loading = true;

static enum huge_mode huge_mode = HUGE_MADVISE;

#define HUGE_SIZE  (512ull * PAGE_SIZE)          /* 2 MiB */

/* Is [address, address + length) all below the end of user memory? Then
   rounding its end up to a page cannot wrap around either. */
static bool in_user_space(uint64_t address, uint64_t length) {
    return address <= USER_SPACE_END && length <= USER_SPACE_END - address;
}

static uint64_t page_up(uint64_t x) {
    return (x + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
}

/* A region that shows a file holds its file system (vfs_hold), so it
   cannot be unmounted under a running program. A copy (fork, a split)
   holds it once more; freeing a region lets go. */
static void area_copied(struct vm_area *a) {
    if (a->object) mem_object_get(a->object);
    if (a->has_file) vfs_hold_again(&a->file);
}

static void area_free(struct vm_area *a) {
    mem_object_put(a->object);
    if (a->has_file) vfs_release(&a->file);
    kfree(a);
}

static struct vm_area *find_in(struct vm_area *list, uint64_t address) {
    for (struct vm_area *a = list; a; a = a->next) {
        if (address >= a->start && address < a->end) return a;
    }
    return NULL;
}

/* A program's threads share its memory map (sys_thread.c): one at a time
   may change it, or fault, holding its process's vm_mutex. A program
   with one thread needs no lock: nothing else uses its map (swap keeps
   out while it is in a system call or a fault; but if swap began when there
   were more threads, it is still busy, and we wait for its end). The
   holder may come back in (a fault inside mmap's own work, a copy to user
   memory): it goes straight on. One that a debugger watches takes the lock too:
   the debugger looks into its memory (trace.c). */
bool vm_enter(struct thread *p) {
    struct thread *me = thread_current();
    if (me == p && __atomic_load_n(&p->extra_threads, __ATOMIC_SEQ_CST) == 0 && !trace_shares_memory(p)) {
        if (__atomic_load_n(&p->reclaim_busy, __ATOMIC_SEQ_CST)) thread_reclaim_wait(p);
        return false;
    }
    if (__atomic_load_n(&p->vm_mutex.owner, __ATOMIC_ACQUIRE) == me) return false;
    mutex_lock(&p->vm_mutex);
    return true;
}

void vm_leave(struct thread *p, bool locked) {
    if (locked) mutex_unlock(&p->vm_mutex);
}

static struct vm_area *find_area(struct thread *t, uint64_t address) {
    return find_in(t->areas, address);
}

bool vm_address_shared(struct thread *t, uint64_t address) {
    struct vm_area *a = find_area(t, address);
    return a != NULL && a->shared;
}

/* The page table bits for a region's rights. PROT_NONE pages are mapped
   without PTE_USER: present (so the frame is kept), but out of reach. */
static uint64_t pte_for(int prot, bool shared) {
    if (prot == PROT_NONE) return PTE_NO_EXECUTE;
    uint64_t flags = PTE_USER;
    if (prot & PROT_WRITE) flags |= PTE_WRITABLE;
    if (!(prot & PROT_EXEC)) flags |= PTE_NO_EXECUTE;
    if (shared) flags |= PTE_SHARED;
    return flags;
}

/* Fill a program page from every segment that has bytes in it (two
   segments may share a page, with the same rights: elf.c checks). */
static void fill_image_page(struct vm_area *list, uint64_t page, uint8_t *data) {
    for (struct vm_area *a = list; a; a = a->next) {
        if (!a->image || page >= a->end || page + PAGE_SIZE <= a->start) continue;
        uint64_t from = page > a->seg_vaddr ? page : a->seg_vaddr;
        uint64_t to = page + PAGE_SIZE;
        if (to > a->seg_vaddr + a->seg_filesz) to = a->seg_vaddr + a->seg_filesz;
        if (from < to) vfs_read(&a->file, a->offset + (from - a->seg_vaddr), data + (from - page), to - from);
    }
}

/* ---- Swap: which pages go out ---------------------------------------------

   When free memory runs low, a program that needs a page first writes
   some pages of programs to swap (swap.c). Which: private pages only (the
   heap, the stack, private mappings and the program's own pages), 4 KiB
   ones that nobody else maps; not mlock'ed ones, not shared ones (their
   frame is all there is), not 2 MiB ones. A page used since the last look
   (the CPU sets its accessed bit) gets a second chance: the bit is
   cleared, and the page goes next time if it is still not used. */

#define SWAP_LOW   512              /* free pages below this: make room first (2 MiB) */
#define SWAP_BATCH 64               /* pages to write out each time (256 KiB) */
#define BATCH      16               /* pages per TLB flush */

static uint64_t reclaim_runs;
static int last_victim;             /* round robin over the programs */

struct taken {
    uint64_t *pte, old, page;
    uint64_t entry;
};

/* Write out a batch: the entries already point at swap slots (taken[i].
   entry); flush the TLB so nobody can still reach the frames, then write
   them and free them. A page that could not be written gets its frame
   back. Returns how many went out. */
static uint64_t write_batch(struct thread *t, bool self, struct taken *taken, int count,
                            uint64_t low, uint64_t high) {
    if (count == 0) return 0;
    if (self) tlb_user_flush(t, low, high);
    else tlb_flush_other(t, low, high);
    uint64_t done = 0;
    for (int i = 0; i < count; i++) {
        uint64_t frame = taken[i].old & PTE_ADDRESS;
        uint64_t entry = swap_write(phys_to_virt(frame));
        if (entry == 0) {
            __atomic_store_n(taken[i].pte, taken[i].old, __ATOMIC_RELEASE);   /* keep it in RAM */
            continue;
        }
        __atomic_store_n(taken[i].pte, entry, __ATOMIC_RELEASE);
        pmm_page_put(frame);
        done++;
    }
    t->resident_pages -= done;
    t->swapped_pages += done;
    return done;
}

/* Take up to `want` pages of [start, end) in t's address space. In the
   first pass (`second_chance`), used pages only lose their accessed bit. */
static uint64_t pageout_range(struct thread *t, bool self, uint64_t start, uint64_t end,
                              uint64_t want, bool second_chance) {
    struct taken taken[BATCH];
    int count = 0;
    uint64_t done = 0, low = 0, high = 0;
    for (uint64_t page = start; page < end && done + (uint64_t)count < want && swap_has_room(); page += PAGE_SIZE) {
        uint64_t *pte = vmm_user_entry(t->address_space, page);
        if (pte == NULL) {                      /* no page table (or a 2 MiB page): skip it all */
            page = ((page + HUGE_SIZE) & ~(HUGE_SIZE - 1)) - PAGE_SIZE;
            continue;
        }
        uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
        if ((old & (PTE_PRESENT | PTE_USER)) != (PTE_PRESENT | PTE_USER)) continue;
        if (old & (PTE_SHARED | PTE_COW)) continue;
        if (pmm_page_shared(old & PTE_ADDRESS)) continue;
        if (second_chance && (old & PTE_ACCESSED)) {
            __atomic_and_fetch(pte, ~PTE_ACCESSED, __ATOMIC_RELAXED);
            continue;
        }
        /* Not present from now on: a touch faults, and the fault waits
           for us (the owner is out of its system calls and faults). The
           slot is known once the TLBs are flushed and the page written;
           until then the entry is "swap, no slot" (an impossible slot
           number, which swap.c refuses). */
        if (!__atomic_compare_exchange_n(pte, &old, PTE_SWAP | PTE_ADDRESS, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            continue;                           /* the CPU just set accessed or dirty: leave it */
        }
        if (count == 0) low = page;
        high = page + PAGE_SIZE;
        taken[count++] = (struct taken){ pte, old, page, 0 };
        if (count == BATCH) {
            done += write_batch(t, self, taken, count, low, high);
            count = 0;
        }
    }
    done += write_batch(t, self, taken, count, low, high);
    return done;
}

/* Take up to `want` of t's pages: its regions, heap and stack. */
static uint64_t pageout_thread(struct thread *t, bool self, uint64_t want) {
    uint64_t done = 0;
    for (int pass = 0; pass < 2 && done < want; pass++) {
        bool second_chance = pass == 0;
        for (struct vm_area *a = t->areas; a && done < want; a = a->next) {
            if (a->shared || a->object || a->locked || a->prot == PROT_NONE) continue;
            done += pageout_range(t, self, a->start, a->end, want - done, second_chance);
        }
        if (done < want && t->brk > t->heap_base) {
            done += pageout_range(t, self, t->heap_base, page_up(t->brk), want - done, second_chance);
        }
        if (done < want && t->user_stack_top) {
            done += pageout_range(t, self, t->user_stack_top - USER_STACK_SIZE, t->user_stack_top,
                                  want - done, second_chance);
        }
    }
    return done;
}

/* Does this thread hold a mutex, other than the one of its own process's
   memory map? Writing to the swap file takes the file system's, and it may
   be the one. (Whoever has a file system's mutex never waits for a map's.) */
static bool holds_other_mutex(void) {
    struct thread *me = thread_current(), *p = thread_process(me);
    bool map = __atomic_load_n(&p->vm_mutex.owner, __ATOMIC_ACQUIRE) == me;
    return me->mutexes_held > (map ? 1 : 0);
}

/* Make room: write up to `want` pages of programs to swap, other programs
   first (round robin), then our own. Returns how many went. May sleep. */
static uint64_t vm_reclaim(uint64_t want) {
    struct thread *me = thread_current();
    if (!swap_has_room() || me == NULL || holds_other_mutex()) return 0;
    me = thread_process(me);                    /* our own pages: our process's */
    __atomic_add_fetch(&reclaim_runs, 1, __ATOMIC_RELAXED);
    uint64_t done = 0;
    for (int tries = 0; tries < 8 && done < want; tries++) {
        struct thread *victim = thread_reclaim_next(last_victim);
        if (victim == NULL) break;
        last_victim = victim->id;
        done += pageout_thread(victim, false, want - done);
        thread_reclaim_end(victim);
    }
    if (done < want && me->address_space && !me->no_swap) {
        bool locked = vm_enter(me);             /* held already, if this is for a page fault */
        done += pageout_thread(me, true, want - done);
        vm_leave(me, locked);
    }
    return done;
}

uint64_t vm_reclaim_runs(void) {
    return reclaim_runs;
}

/* A frame for a program's page. Short of memory, with swap on: make room
   first, and once more if there was none. */
static uint64_t alloc_user_frame(void) {
    if (swap_enabled() && pmm_free_frames() < SWAP_LOW) vm_reclaim(SWAP_BATCH);
    uint64_t frame = pmm_alloc_page_for(PAGE_USER);
    if (frame == 0 && swap_enabled() && vm_reclaim(SWAP_BATCH) > 0) frame = pmm_alloc_page_for(PAGE_USER);
    return frame;
}

/* Read a page back from swap into a new frame (a fault on it). */
static bool swap_in_page(struct thread *t, uint64_t page, uint64_t *entry, uint64_t flags) {
    uint64_t swapped = *entry;
    uint64_t frame = alloc_user_frame();
    if (frame == 0) {
        t->out_of_memory = true;
        return false;
    }
    if (!swap_read(swapped, phys_to_virt(frame))) {
        pmm_free_page(frame);
        return false;                           /* an I/O error: SIGSEGV */
    }
    /* Nobody else changed the entry meanwhile: it is ours (we are in a
       fault), and swap leaves programs in a fault alone. */
    if (!vmm_map_user(t->address_space, page, frame, flags)) {
        pmm_free_page(frame);
        t->out_of_memory = true;
        return false;
    }
    swap_slot_put(swapped);
    t->swapped_pages--;
    t->swap_ins++;
    t->resident_pages++;
    return true;
}

/* Item 83: the block cache's own page for a page of a private region that is
   all file, to be mapped read-only and copied on the first write. So
   programs that run the same file share its pages with each other and with
   the cache. 0 if there is none to use. */
static uint64_t cached_file_page(struct vm_area *list, uint64_t page, struct vm_area *a) {
    if (a == NULL || !a->has_file) return 0;
    uint64_t at;
    if (a->image) {
        if (page < a->seg_vaddr || page + PAGE_SIZE > a->seg_vaddr + a->seg_filesz) return 0;
        at = a->offset + (page - a->seg_vaddr);
        for (struct vm_area *other = list; other; other = other->next) {
            if (other != a && other->image && page < other->end && page + PAGE_SIZE > other->start) return 0;
        }
    } else {
        at = a->offset + (page - a->start);
    }
    if (at % PAGE_SIZE || at + PAGE_SIZE > a->file.size) return 0;
    struct vfs_page cached;
    return vfs_map_page(&a->file, at, false, &cached) ? cached.frame : 0;
}

/* Make one page for region `a` (or the heap or stack, for NULL) in
   `space`: zeroed, then filled from its file. If it is not about to be
   written (`write`), it may be the block cache's. */
static bool make_page(uint64_t space, struct vm_area *list, uint64_t page, uint64_t flags,
                      struct vm_area *a, bool write) {
    uint64_t frame = write ? 0 : cached_file_page(list, page, a);
    if (frame) {
        /* PTE_COW even if the region is read-only: mprotect may change that. */
        if (vmm_map_user(space, page, frame, (flags & ~PTE_WRITABLE) | PTE_COW)) return true;
        pmm_page_put(frame);
        return false;
    }
    frame = alloc_user_frame();
    if (frame == 0) return false;
    uint8_t *data = phys_to_virt(frame);
    memset(data, 0, PAGE_SIZE);
    if (a && a->image) {
        fill_image_page(list, page, data);
    } else if (a && a->has_file) {
        uint64_t at = a->offset + (page - a->start);
        if (at < a->file.size) vfs_read(&a->file, at, data, PAGE_SIZE);   /* the rest stays 0 */
    }
    if (!vmm_map_user(space, page, frame, flags)) {
        pmm_free_page(frame);
        return false;
    }
    return true;
}

static bool map_page(struct thread *t, uint64_t page, uint64_t flags, struct vm_area *a, bool write) {
    if (!make_page(t->address_space, t->areas, page, flags, a, write)) {
        t->out_of_memory = true;
        return false;
    }
    if (a && a->image) t->image_pages++;
    else t->page_faults++;
    t->resident_pages++;
    return true;
}

/* A fault in anonymous memory that may use 2 MiB pages: map the whole
   aligned 2 MiB around `page` at once, if it lies in region `a` and
   nothing in it is mapped yet. False if not (then a 4 KiB page is used:
   also when no 2 MiB block of RAM is free). */
static bool try_huge_page(struct thread *t, uint64_t page, uint64_t flags, struct vm_area *a) {
    if (a == NULL || a->image || a->has_file || a->object || huge_mode == HUGE_NEVER) return false;
    if (huge_mode == HUGE_MADVISE && !a->huge) return false;
    uint64_t start = page & ~(HUGE_SIZE - 1);
    if (start < a->start || start + HUGE_SIZE > a->end) return false;
    uint64_t phys = pmm_alloc_pages(9);
    if (phys == 0) return false;
    pmm_set_owner(phys, 512, PAGE_USER);
    memset(phys_to_virt(phys), 0, HUGE_SIZE);
    if (!vmm_map_user_huge(t->address_space, start, phys, flags)) {
        pmm_free_pages(phys, 9);                 /* something is mapped there in 4 KiB pages */
        return false;
    }
    t->page_faults++;
    t->huge_faults++;
    t->resident_pages += 512;
    return true;
}

bool vm_add_image_segment(struct vm_area **list, const struct vfs_node *file, uint64_t vaddr,
                          uint64_t memsz, uint64_t offset, uint64_t filesz, uint64_t pte_flags) {
    struct vm_area *a = kmalloc(sizeof(*a));
    if (a == NULL) return false;
    memset(a, 0, sizeof(*a));
    a->start = align_down(vaddr);
    a->end = align_up(vaddr + memsz);
    a->image = a->has_file = true;
    a->file = *file;
    vfs_hold(&a->file);
    a->offset = offset;
    a->seg_vaddr = vaddr;
    a->seg_filesz = filesz;
    a->prot = PROT_READ | (pte_flags & PTE_WRITABLE ? PROT_WRITE : 0) |
              (pte_flags & PTE_NO_EXECUTE ? 0 : PROT_EXEC);
    a->next = *list;
    *list = a;
    return true;
}

bool vm_load_image_now(uint64_t space, struct vm_area *list, uint64_t *pages) {
    *pages = 0;
    if (lazy_loading) return true;
    for (struct vm_area *a = list; a; a = a->next) {
        if (!a->image) continue;
        for (uint64_t page = a->start; page < a->end; page += PAGE_SIZE) {
            if (vmm_translate_user(space, page)) continue;   /* shared with another segment */
            if (!make_page(space, list, page, pte_for(a->prot, false), a, false)) return false;
            (*pages)++;
        }
    }
    return true;
}

void vm_free_list(struct vm_area *list) {
    while (list) {
        struct vm_area *next = list->next;
        area_free(list);
        list = next;
    }
}

/* ASLR: where a new program's heap and mmap regions start. With it off,
   always the same places. The heap moves by up to 256 MiB (in pages),
   the mmap area by up to 512 GiB (in 2 MiB steps, so 2 MiB pages still
   line up). */
void vm_new_layout(struct thread *t) {
    bool random = user_aslr();
    uint64_t heap_pages = random ? random_u64() & 0xFFFF : 0;               /* 65536 places */
    uint64_t mmap_steps = random ? random_u64() & 0x3FFFF : 0;              /* 262144 places */
    t->heap_base = USER_HEAP_START + heap_pages * PAGE_SIZE;
    t->brk = t->heap_base;
    t->mmap_next = MMAP_BASE + mmap_steps * HUGE_SIZE;
}

void vm_set_huge_mode(enum huge_mode mode) {
    huge_mode = mode;
}

enum huge_mode vm_huge_mode(void) {
    return huge_mode;
}

void vm_set_lazy_loading(bool on) {
    lazy_loading = on;
}

bool vm_lazy_loading(void) {
    return lazy_loading;
}

/* What `address` is promised as: its page flags, or 0 if nothing (or
   PROT_NONE). The heap and stack are read + write. */
static uint64_t promised(struct thread *t, uint64_t address, struct vm_area **area) {
    *area = NULL;
    if (address >= t->heap_base && address < page_up(t->brk)) {
        return PTE_USER | PTE_WRITABLE | PTE_NO_EXECUTE;
    }
    /* The stack: USER_STACK_SIZE below its top, though only its top page
       is there when the program starts. */
    if (address < t->user_stack_top && address >= t->user_stack_top - USER_STACK_SIZE) {
        return PTE_USER | PTE_WRITABLE | PTE_NO_EXECUTE;
    }
    struct vm_area *a = find_area(t, address);
    if (a == NULL || a->prot == PROT_NONE) return 0;
    *area = a;
    return pte_for(a->prot, a->shared);
}

/* A page of a shared object (shm or a file mapped MAP_SHARED): the
   object's own frame, so every mapping sees the same bytes. */
static bool map_object_page(struct thread *t, uint64_t page, uint64_t flags, struct vm_area *a) {
    uint64_t index = (a->offset + (page - a->start)) / PAGE_SIZE;
    bool oom;
    uint64_t frame = mem_object_page(a->object, index, &oom);
    if (frame == 0) {
        t->out_of_memory = oom;                  /* else past the end: SIGSEGV */
        return false;
    }
    if (!vmm_map_user(t->address_space, page, frame, flags)) {
        pmm_page_put(frame);
        t->out_of_memory = true;
        return false;
    }
    t->page_faults++;
    t->resident_pages++;
    return true;
}

/* Note which pages of [start, end) in object region `a` were written (the
   CPU sets the dirty bit), so they are written back to the file; clear
   the bits. True if any was. The caller flushes the TLB if the pages stay
   mapped, so later writes set the bit again. */
static bool harvest_dirty(struct thread *t, struct vm_area *a, uint64_t start, uint64_t end) {
    if (a->object == NULL || !mem_object_is_file(a->object)) return false;
    bool any = false;
    for (uint64_t page = start; page < end; page += PAGE_SIZE) {
        uint64_t *pte = vmm_user_pte(t->address_space, page);
        if (pte == NULL || !(*pte & PTE_DIRTY)) continue;
        *pte &= ~PTE_DIRTY;
        mem_object_dirty(a->object, (a->offset + (page - a->start)) / PAGE_SIZE);
        any = true;
    }
    return any;
}

/* Write back what region `a` wrote in [start, end) of its file. */
static int64_t sync_area(struct thread *t, struct vm_area *a, uint64_t start, uint64_t end) {
    if (a->object == NULL || !mem_object_is_file(a->object)) return 0;
    /* From here on a write sets the dirty bit again. */
    if (harvest_dirty(t, a, start, end)) tlb_user_flush(t, start, end);
    uint64_t first = (a->offset + (start - a->start)) / PAGE_SIZE;
    uint64_t last = (a->offset + (end - a->start)) / PAGE_SIZE - 1;
    return mem_object_writeback(a->object, first, last);
}

void vm_sync_all(struct thread *t) {
    t = thread_process(t);
    bool locked = vm_enter(t);
    for (struct vm_area *a = t->areas; a; a = a->next) {
        if (a->object) sync_area(t, a, a->start, a->end);
    }
    vm_leave(t, locked);
}

/* A write to a copy-on-write page (fork, or the block cache's). If nobody else maps the frame
   any more, it is simply ours: make it writable. Otherwise copy it. */
static bool copy_on_write(struct thread *t, uint64_t page, uint64_t *pte) {
    uint64_t old = *pte & PTE_ADDRESS;
    if (!pmm_page_shared(old)) {
        if (!vmm_make_writable(pte, page, old)) return false;
        t->cow_reused++;
    } else {
        uint64_t frame = alloc_user_frame();
        if (frame == 0) return false;
        memcpy(phys_to_virt(frame), phys_to_virt(old), PAGE_SIZE);
        if (!vmm_make_writable(pte, page, frame)) {
            pmm_free_page(frame);
            return false;
        }
        pmm_page_put(old);
        t->cow_copies++;
    }
    /* The old read-only entry may be in this CPU's TLB (and, if the
       program ran elsewhere before, in another's). */
    tlb_user_flush(t, page, page + PAGE_SIZE);
    return true;
}

static bool fault(struct thread *t, uint64_t address, bool write, bool missing) {
    uint64_t page = address & ~(uint64_t)(PAGE_SIZE - 1);
    struct vm_area *a;
    uint64_t flags = promised(t, page, &a);
    if (flags == 0 || (write && !(flags & PTE_WRITABLE))) return false;
    /* While we waited for the map, another thread may have faulted on the same
       page and put it there, or copied it: then ours is done too. (Not when a
       page was there and did not allow a read or a jump: that is real.) */
    if ((missing || write) && vmm_is_user_page(page, write)) return true;
    uint64_t *pte = vmm_user_pte(t->address_space, page);
    if (pte) {
        /* There already: only a write to a copy-on-write page is ours to
           fix. Anything else is a real fault. */
        if (write && (*pte & PTE_COW)) {
            if (copy_on_write(t, page, pte)) return true;
            t->out_of_memory = true;
            return false;
        }
        return false;
    }
    uint64_t *entry = vmm_user_entry(t->address_space, page);
    if (entry && (*entry & PTE_SWAP)) return swap_in_page(t, page, entry, flags);
    if (a && a->object) return map_object_page(t, page, flags, a);
    if (try_huge_page(t, page, flags, a)) return true;
    return map_page(t, page, flags, a, write);
}

bool vm_fault(uint64_t address, bool write, bool missing) {
    struct thread *me = thread_current();
    struct thread *t = thread_process(me);      /* the memory map is the process's */
    t->out_of_memory = false;
    if (t->address_space == 0 || address >= USER_SPACE_END) return false;
    /* Our page tables may change from here: swap must keep out (and we
       wait if it is taking our pages right now). */
    uint64_t start = tsc_now();
    __atomic_add_fetch(&t->in_fault, 1, __ATOMIC_SEQ_CST);
    thread_reclaim_wait(t);
    bool locked = vm_enter(t);
    bool ok = fault(t, address, write, missing);
    vm_leave(t, locked);
    __atomic_sub_fetch(&t->in_fault, 1, __ATOMIC_SEQ_CST);
    me->sys_tsc += tsc_now() - start;           /* kernel time (time command) */
    return ok;
}

/* The page of t's memory at `page`, there and in RAM. NULL if nothing is
   promised there. With t's memory map held. */
static uint64_t *page_of(struct thread *t, uint64_t page, struct vm_area **a) {
    uint64_t flags = promised(t, page, a);
    if (flags == 0) return NULL;
    uint64_t *pte = vmm_user_pte(t->address_space, page);
    if (pte) return pte;
    uint64_t *entry = vmm_user_entry(t->address_space, page);
    bool ok = entry && (*entry & PTE_SWAP) ? swap_in_page(t, page, entry, flags) :
              *a && (*a)->object           ? map_object_page(t, page, flags, *a) :
                                             map_page(t, page, flags, *a, false);
    t->out_of_memory = false;                   /* that is about its own faults */
    return ok ? vmm_user_pte(t->address_space, page) : NULL;
}

/* Give t a copy of its own of a page that others map too, or that is the block
   cache's, with the same rights. */
static bool own_page(struct thread *t, uint64_t page, uint64_t *pte) {
    uint64_t old = *pte & PTE_ADDRESS;
    if (!(*pte & PTE_COW) && !pmm_page_shared(old)) return true;
    uint64_t frame = alloc_user_frame();
    if (frame == 0) return false;
    memcpy(phys_to_virt(frame), phys_to_virt(old), PAGE_SIZE);
    struct vm_area *a;
    if (!vmm_map_user(t->address_space, page, frame, promised(t, page, &a))) {
        pmm_free_page(frame);
        return false;
    }
    pmm_page_put(old);
    t->cow_copies++;
    return true;
}

uint64_t vm_look(struct thread *t, uint64_t address, void *data, uint64_t length, bool write) {
    uint64_t done = 0;
    while (done < length && address + done < USER_SPACE_END) {
        uint64_t at = address + done, page = at & ~(uint64_t)(PAGE_SIZE - 1);
        uint64_t part = page + PAGE_SIZE - at;
        if (part > length - done) part = length - done;
        struct vm_area *a;
        uint64_t *pte = page_of(t, page, &a);
        if (pte == NULL) break;
        if (write && !(*pte & PTE_WRITABLE)) {
            if (a && a->shared) break;          /* it would change for others too */
            if (!own_page(t, page, pte)) break;
            tlb_flush_other(t, page, page + PAGE_SIZE);
        }
        uint8_t *there = (uint8_t *)phys_to_virt(*pte & PTE_ADDRESS) + (at - page);
        if (write) memcpy(there, (const uint8_t *)data + done, part);
        else memcpy((uint8_t *)data + done, there, part);
        done += part;
    }
    return done;
}

static void first_region(struct ptrace_map *out, uint64_t address, uint64_t start, uint64_t end, int prot,
                         uint64_t offset, const char *name) {
    if (end <= address || end <= start || (out->end && start >= out->start)) return;
    out->start = start;
    out->end = end;
    out->prot = prot;
    out->offset = offset;
    memset(out->name, 0, sizeof(out->name));
    memcpy(out->name, name, strlen(name));      /* PATH_MAX or VFS_NAME_MAX at most, with the 0 */
}

bool vm_describe(struct thread *t, uint64_t address, struct ptrace_map *out) {
    _Static_assert(sizeof(out->name) >= PATH_MAX && sizeof(out->name) >= VFS_NAME_MAX, "a name must fit");
    const char *last = t->program;
    for (const char *c = t->program; *c; c++) if (*c == '/') last = c + 1;
    out->end = 0;
    for (struct vm_area *a = t->areas; a; a = a->next) {
        uint64_t offset = a->image ? a->offset - (a->seg_vaddr - a->start) : a->offset;
        const char *name = !a->has_file ? "" : a->image && strcmp(a->file.name, last) == 0 ? t->program : a->file.name;
        first_region(out, address, a->start, a->end, a->prot, offset, name);
    }
    first_region(out, address, t->heap_base, page_up(t->brk), PROT_READ | PROT_WRITE, 0, "[heap]");
    first_region(out, address, t->user_stack_top - USER_STACK_SIZE, t->user_stack_top, PROT_READ | PROT_WRITE, 0,
                 "[stack]");
    return out->end != 0;
}

bool vm_is_stack_guard(const struct thread *t, uint64_t address) {
    uint64_t bottom = t->user_stack_top - USER_STACK_SIZE;
    return t->user_stack_top != 0 && address < bottom && address >= bottom - USER_STACK_GUARD;
}

bool vm_populate(uint64_t address, bool write) {
    return vm_fault(address, write, true);
}

static bool overlaps(struct thread *t, uint64_t start, uint64_t end) {
    for (struct vm_area *a = t->areas; a; a = a->next) {
        if (start < a->end && a->start < end) return true;
    }
    return false;
}

/* Unmap the pages in [start, end) that are there, and let go of them once
   no TLB can reach them (a page fork shared is only freed by its last
   user). In batches, to keep the kernel stack small. */
static void unmap_range(struct thread *t, uint64_t start, uint64_t end) {
    uint64_t frames[64];
    while (start < end) {
        /* A whole 2 MiB page in the range goes in one step. */
        uint64_t huge;
        if ((start & (HUGE_SIZE - 1)) == 0 && end - start >= HUGE_SIZE &&
            (huge = vmm_unmap_user_huge(t->address_space, start)) != 0) {
            tlb_user_flush(t, start, start + HUGE_SIZE);
            for (uint64_t k = 0; k < 512; k++) pmm_page_put(huge + k * PAGE_SIZE);
            t->resident_pages -= 512;
            start += HUGE_SIZE;
            continue;
        }
        uint64_t batch_start = start;
        int count = 0;
        /* (vmm_unmap_user splits a 2 MiB page the range only partly covers.) */
        for (; start < end && count < 64; start += PAGE_SIZE) {
            if ((start & (HUGE_SIZE - 1)) == 0 && start != batch_start) break;   /* maybe a 2 MiB page next */
            uint64_t *entry = vmm_user_entry(t->address_space, start);
            if (entry && (*entry & PTE_SWAP) && t->swapped_pages) t->swapped_pages--;   /* its slot goes too */
            uint64_t frame = vmm_unmap_user(t->address_space, start);
            if (frame) frames[count++] = frame;
        }
        tlb_user_flush(t, batch_start, start);
        for (int i = 0; i < count; i++) pmm_page_put(frames[i]);
        t->resident_pages -= (uint64_t)count;
    }
}

/* What the program's address space holds, in bytes: its regions, heap
   and stack (RLIMIT_AS limits this). */
static uint64_t vm_size(const struct thread *t) {
    uint64_t total = USER_STACK_SIZE;
    if (t->brk > t->heap_base) total += page_up(t->brk) - t->heap_base;
    for (struct vm_area *a = t->areas; a; a = a->next) total += a->end - a->start;
    return total;
}

static bool over_limit(const struct thread *t, uint64_t more) {
    uint64_t limit = t->limits[RLIMIT_AS].rlim_cur;
    return limit != RLIM_INFINITY && vm_size(t) + more > limit;
}

/* Make sure no region crosses `at`: split the one that does in two. */
static bool split_at(struct thread *t, uint64_t at) {
    struct vm_area *a = find_area(t, at);
    if (a == NULL || a->start == at) return true;
    struct vm_area *tail = kmalloc(sizeof(*tail));
    if (tail == NULL) return false;
    *tail = *a;
    tail->start = at;
    if (!a->image) tail->offset = a->offset + (at - a->start);   /* image: offset is at seg_vaddr */
    area_copied(tail);
    a->end = at;
    a->next = tail;
    return true;
}

/* Is every page of [start, end) in some region? */
static bool covered(struct thread *t, uint64_t start, uint64_t end) {
    for (uint64_t page = start; page < end;) {
        struct vm_area *a = find_area(t, page);
        if (a == NULL) return false;
        page = a->end;
    }
    return true;
}

static int64_t munmap_locked(uint64_t address, uint64_t length) {
    struct thread *t = process_current();
    if ((address & (PAGE_SIZE - 1)) || length == 0 || !in_user_space(address, length)) return -EINVAL;
    uint64_t end = page_up(address + length);
    if (!split_at(t, address) || !split_at(t, end)) return -ENOMEM;
    for (struct vm_area **link = &t->areas; *link;) {
        struct vm_area *a = *link;
        if (a->start >= address && a->end <= end) {
            sync_area(t, a, a->start, a->end);      /* a shared file mapping: write it back */
            unmap_range(t, a->start, a->end);
            *link = a->next;
            area_free(a);
        } else {
            link = &a->next;
        }
    }
    return 0;                       /* POSIX: unmapping nothing is not an error */
}

static int64_t mmap_locked(uint64_t address, uint64_t length, int prot, int flags, int fd, uint64_t offset) {
    struct thread *t = process_current();
    int sharing = flags & (MAP_SHARED | MAP_PRIVATE);
    if (length == 0 || length > (1ull << 40) || (offset & (PAGE_SIZE - 1)) ||
        (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) ||
        (flags & ~(MAP_SHARED | MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS | MAP_POPULATE | MAP_HUGETLB)) ||
        (sharing != MAP_SHARED && sharing != MAP_PRIVATE) ||
        ((flags & MAP_HUGETLB) && !(flags & MAP_ANONYMOUS))) {
        return -EINVAL;
    }
    if ((flags & MAP_FIXED) && (address & (PAGE_SIZE - 1))) return -EINVAL;
    /* The mapping policy: never writable and executable. Only a file has code. */
    if (!mapping_allowed(MMAP_BASE, pte_for(prot, sharing == MAP_SHARED)) ||
        ((prot & PROT_EXEC) && (flags & MAP_ANONYMOUS))) {
        return -EACCES;
    }
    length = page_up(length);
    /* Where each page is in the file must not wrap around to its start. */
    if (!(flags & MAP_ANONYMOUS) && offset > INT64_MAX - length) return -EOVERFLOW;
    struct vm_area *a = kmalloc(sizeof(*a));
    if (a == NULL) return -ENOMEM;
    memset(a, 0, sizeof(*a));
    if (!(flags & MAP_ANONYMOUS) && sharing == MAP_PRIVATE) {
        int64_t error = syscall_file_node(fd, &a->file);
        if (error < 0) {
            kfree(a);
            return error;
        }
        a->has_file = true;
        a->offset = offset;
    }
    if (sharing == MAP_SHARED && !(flags & MAP_ANONYMOUS)) {
        /* A shm object, or a file: every program mapping it shares its
           pages (and a file's are written back). */
        int64_t error = syscall_shared_object(fd, (prot & PROT_WRITE) != 0, &a->object, &a->read_only);
        if (error < 0) {
            kfree(a);
            return error;
        }
        a->offset = offset;
    }
    bool fits = address >= MMAP_BASE && address + length <= MMAP_END && address + length > address;
    if (flags & MAP_FIXED) {
        int64_t error = fits ? vm_munmap(address, length) : -ENOMEM;     /* replaces what was there */
        if (error) {
            mem_object_put(a->object);
            kfree(a);
            return error;
        }
    }
    if (over_limit(t, length)) {                      /* RLIMIT_AS: refuse cleanly */
        mem_object_put(a->object);
        kfree(a);
        return -ENOMEM;
    }
    if (flags & MAP_FIXED) {
        /* the address is decided */
    } else if ((address & (PAGE_SIZE - 1)) || !fits || overlaps(t, address, address + length)) {
        /* No address, or the hint does not fit: the next free place above
           MMAP_BASE (never reused below the high-water mark: simple, and
           there is room). Regions of 2 MiB or more start on a 2 MiB
           boundary, so 2 MiB pages can fit in them. */
        if (t->mmap_next < MMAP_BASE) t->mmap_next = MMAP_BASE;     /* (vm_new_layout sets it) */
        if (length >= HUGE_SIZE) t->mmap_next = (t->mmap_next + HUGE_SIZE - 1) & ~(HUGE_SIZE - 1);
        address = t->mmap_next;
        if (address + length > MMAP_END) {
            mem_object_put(a->object);
            kfree(a);
            return -ENOMEM;
        }
        t->mmap_next += length + PAGE_SIZE;           /* a gap page between regions */
    }
    a->start = address;
    a->end = address + length;
    a->prot = prot;
    a->shared = sharing == MAP_SHARED;
    a->huge = (flags & MAP_HUGETLB) != 0;
    if (a->has_file) vfs_hold(&a->file);
    a->next = t->areas;
    t->areas = a;
    if ((flags & MAP_POPULATE) && prot != PROT_NONE) {
        for (uint64_t page = a->start; page < a->end;) {
            uint64_t before = t->resident_pages, rights = pte_for(prot, a->shared);
            if (a->object ? !map_object_page(t, page, rights, a)
                          : !try_huge_page(t, page, rights, a) && !map_page(t, page, rights, a, false)) {
                break;                                /* the rest come on demand */
            }
            t->page_faults--;                         /* not a fault: asked for */
            page += (t->resident_pages - before) * PAGE_SIZE;
        }
    }
    return (int64_t)address;
}

static int64_t mprotect_locked(uint64_t address, uint64_t length, int prot) {
    struct thread *t = process_current();
    if ((address & (PAGE_SIZE - 1)) || (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))) return -EINVAL;
    if (!in_user_space(address, length)) return -ENOMEM;
    uint64_t end = page_up(address + length);
    if (address == end) return 0;
    if (!covered(t, address, end)) return -ENOMEM;   /* POSIX: part of it is not mapped */
    for (struct vm_area *a = t->areas; a; a = a->next) {
        if (a->start >= end || a->end <= address) continue;
        if (a->read_only && (prot & PROT_WRITE)) return -EACCES;
        /* What could be written never becomes executable, nor the other way round. */
        if (!mapping_change_allowed(a->start, pte_for(a->prot, a->shared), pte_for(prot, a->shared))) return -EACCES;
    }
    if (!split_at(t, address) || !split_at(t, end)) return -ENOMEM;
    for (struct vm_area *a = t->areas; a; a = a->next) {
        if (a->start < address || a->end > end) continue;
        a->prot = prot;
        uint64_t flags = pte_for(prot, a->shared);
        /* The pages already there take the new rights now. */
        for (uint64_t page = a->start; page < a->end; page += PAGE_SIZE) {
            if (!vmm_protect_user(t->address_space, page, flags)) return -EACCES;    /* checked above: a bug */
        }
    }
    tlb_user_flush(t, address, end);
    return 0;
}

static int64_t brk_locked(uint64_t new_end) {
    struct thread *t = process_current();
    if (t->brk < t->heap_base) t->brk = t->heap_base;
    if (new_end == 0) return (int64_t)t->brk;       /* where is it? */
    if (new_end < t->heap_base || new_end > t->heap_base + t->heap_limit ||
        (page_up(new_end) > page_up(t->brk) && over_limit(t, page_up(new_end) - page_up(t->brk)))) {
        return (int64_t)t->brk;                     /* refused: Linux says so by not moving */
    }
    if (page_up(new_end) < page_up(t->brk)) unmap_range(t, page_up(new_end), page_up(t->brk));
    t->brk = new_end;
    return (int64_t)new_end;
}

static int64_t range_call_locked(uint64_t address, uint64_t length, int what) {
    struct thread *t = process_current();
    if (address & (PAGE_SIZE - 1)) return -EINVAL;
    if (!in_user_space(address, length)) return -ENOMEM;
    uint64_t end = page_up(address + length);
    if (what == VM_MSYNC) {
        /* Write back what shared file mappings in the range wrote. */
        if (!covered(t, address, end)) return -ENOMEM;
        int64_t result = 0;
        for (struct vm_area *a = t->areas; a; a = a->next) {
            uint64_t from = a->start > address ? a->start : address;
            uint64_t to = a->end < end ? a->end : end;
            if (from >= to || a->object == NULL) continue;
            int64_t r = sync_area(t, a, from, to);
            if (r < 0) result = r;
            tlb_user_flush(t, from, to);             /* so new writes set the dirty bit again */
        }
        return result;
    }
    if (what == VM_MLOCK || what == VM_WILLNEED) {
        /* Map the range now (reading back what is in swap). mlock also
           keeps it in RAM: its regions are marked so swap leaves them
           alone; the heap and stack have no region, so locking any of
           them keeps the whole program in. */
        for (uint64_t page = address; page < end; page += PAGE_SIZE) {
            struct vm_area *a;
            if (promised(t, page, &a) == 0) return -ENOMEM;
            if (!vmm_user_pte(t->address_space, page) && !vm_fault(page, false, true)) return -ENOMEM;
        }
        if (what == VM_MLOCK) {
            if (!split_at(t, address) || !split_at(t, end)) return -ENOMEM;
            for (struct vm_area *a = t->areas; a; a = a->next) {
                if (a->start >= address && a->end <= end) a->locked = true;
            }
            for (uint64_t page = address; page < end; page += PAGE_SIZE) {
                if (find_area(t, page) == NULL) {
                    t->no_swap = true;
                    break;
                }
            }
        }
        return 0;
    }
    if (what == VM_MUNLOCK) {
        if (!split_at(t, address) || !split_at(t, end)) return -ENOMEM;
        for (struct vm_area *a = t->areas; a; a = a->next) {
            if (a->start >= address && a->end <= end) a->locked = false;
        }
        return 0;
    }
    if (what == VM_PAGEOUT) {
        /* MADV_PAGEOUT: write the range's private pages to swap now. */
        if (!covered(t, address, end)) return -ENOMEM;
        if (!swap_enabled()) return 0;          /* advice: nothing to do */
        if (holds_other_mutex()) return -EAGAIN;
        for (struct vm_area *a = t->areas; a; a = a->next) {
            uint64_t from = a->start > address ? a->start : address;
            uint64_t to = a->end < end ? a->end : end;
            if (from >= to || a->shared || a->object || a->locked) continue;
            pageout_range(t, true, from, to, ~0ull, false);
        }
        return 0;
    }
    if (what == VM_HUGEPAGE || what == VM_NOHUGEPAGE) {
        /* Mark the anonymous regions in the range; later faults there may
           take 2 MiB pages. Pages already mapped stay as they are. */
        if (!covered(t, address, end)) return -ENOMEM;
        if (!split_at(t, address) || !split_at(t, end)) return -ENOMEM;
        for (struct vm_area *a = t->areas; a; a = a->next) {
            if (a->start >= address && a->end <= end && !a->has_file) a->huge = what == VM_HUGEPAGE;
        }
        return 0;
    }
    if (what == VM_DONTNEED) {
        /* Drop the pages of private regions: they come back zeroed, or
           read from the file again. Shared pages are kept: they are all
           there is of that memory. */
        if (!covered(t, address, end)) return -ENOMEM;
        for (struct vm_area *a = t->areas; a; a = a->next) {
            uint64_t from = a->start > address ? a->start : address;
            uint64_t to = a->end < end ? a->end : end;
            if (from < to && !a->shared) unmap_range(t, from, to);
        }
        return 0;
    }
    return 0;                                       /* munlock, and the other advice */
}

bool vm_prepare_fork(struct thread *t) {
    /* A MAP_SHARED page must be the same frame in both: pages not touched
       yet would otherwise each get their own when touched. */
    for (struct vm_area *a = t->areas; a; a = a->next) {
        if (!a->shared || a->object || a->prot == PROT_NONE) continue;   /* objects keep their pages */
        for (uint64_t page = a->start; page < a->end; page += PAGE_SIZE) {
            if (vmm_user_pte(t->address_space, page)) continue;
            if (!map_page(t, page, pte_for(a->prot, true), a, true)) return false;
            t->page_faults--;
        }
    }
    return true;
}

bool vm_copy_areas(const struct thread *from, struct thread *to) {
    struct vm_area **tail = &to->areas;
    for (struct vm_area *a = from->areas; a; a = a->next) {
        struct vm_area *copy = kmalloc(sizeof(*copy));
        if (copy == NULL) return false;           /* the caller frees what was copied */
        *copy = *a;
        copy->next = NULL;
        area_copied(copy);
        *tail = copy;
        tail = &copy->next;
    }
    to->mmap_next = from->mmap_next;
    to->heap_base = from->heap_base;
    to->brk = from->brk;
    to->heap_limit = from->heap_limit;
    to->user_stack_top = from->user_stack_top;
    to->resident_pages = from->resident_pages;     /* every page is shared with it now */
    to->swapped_pages = from->swapped_pages;       /* and every slot in swap */
    to->no_swap = from->no_swap;
    return true;
}

void vm_forget(struct thread *t) {
    while (t->areas) {
        struct vm_area *a = t->areas;
        t->areas = a->next;
        area_free(a);
    }
    t->mmap_next = 0;
}

void user_exec_reset(struct thread *t) {
    vm_forget(t);                   /* the old address space, pages and all, is gone */
    vm_new_layout(t);
    t->page_faults = t->cow_copies = t->cow_reused = t->huge_faults = 0;
    t->resident_pages = t->swapped_pages = t->swap_ins = 0;
    t->no_swap = false;
}

void vm_stats(struct vm_stats *out) {
    struct thread *t = process_current();
    bool locked = vm_enter(t);
    memset(out, 0, sizeof(*out));
    out->faults = t->page_faults;
    out->image_pages = t->image_pages;
    out->cow_copies = t->cow_copies;
    out->cow_reused = t->cow_reused;
    out->huge_pages = t->huge_faults;
    out->resident_pages = t->resident_pages;
    out->swapped_pages = t->swapped_pages;
    out->swap_ins = t->swap_ins;
    for (struct vm_area *a = t->areas; a; a = a->next) {
        if (a->image) continue;                     /* the program's own pages: image_pages */
        for (uint64_t page = a->start; page < a->end; page += PAGE_SIZE) {
            if (vmm_translate_user(t->address_space, page)) out->mapped_pages++;
        }
    }
    out->free_pages = pmm_free_frames();
    vm_leave(t, locked);
}

int64_t vm_munmap(uint64_t address, uint64_t length) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    int64_t result = munmap_locked(address, length);
    vm_leave(p, locked);
    return result;
}

int64_t vm_mmap(uint64_t address, uint64_t length, int prot, int flags, int fd, uint64_t offset) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    int64_t result = mmap_locked(address, length, prot, flags, fd, offset);
    vm_leave(p, locked);
    return result;
}

int64_t vm_mprotect(uint64_t address, uint64_t length, int prot) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    int64_t result = mprotect_locked(address, length, prot);
    vm_leave(p, locked);
    return result;
}

int64_t vm_brk(uint64_t new_end) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    int64_t result = brk_locked(new_end);
    vm_leave(p, locked);
    return result;
}

int64_t vm_range_call(uint64_t address, uint64_t length, int what) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    int64_t result = range_call_locked(address, length, what);
    vm_leave(p, locked);
    return result;
}
