#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "limine.h"

/* Bits in a page table entry. */
#define PTE_PRESENT    (1ull << 0)   /* the mapping exists               */
#define PTE_WRITABLE   (1ull << 1)   /* writes are allowed               */
#define PTE_USER       (1ull << 2)   /* user programs may use it         */
#define PTE_WRITE_THROUGH (1ull << 3) /* PWT: picks PAT entry 1, which vmm_init_pat_cpu makes write-combining */
#define PTE_NO_CACHE   (1ull << 4)   /* for device memory                */
#define PTE_ACCESSED   (1ull << 5)   /* set by the CPU when the page is used */
#define PTE_DIRTY      (1ull << 6)   /* set by the CPU when the page is written */
#define PTE_HUGE       (1ull << 7)   /* in a directory entry: a 2 MiB page */
#define PTE_GLOBAL     (1ull << 8)   /* in every address space: kept in the TLB across CR3 loads (step 44) */
/* Bits 9-11 are the kernel's own: the CPU ignores them. */
#define PTE_COW        (1ull << 9)   /* read-only until written: then copied (fork) */
#define PTE_SHARED     (1ull << 10)  /* a MAP_SHARED page: fork shares it writable */
#define PTE_SWAP       (1ull << 11)  /* not present: the page is in swap slot (address >> 12) */
#define PTE_ADDRESS    0x000FFFFFFFFFF000ull   /* the physical address in an entry */
#define PTE_NO_EXECUTE (1ull << 63)  /* code may not run from it         */

/* Caching modes for vmm_set_caching. Write-combining (WC) gathers
   writes in the CPU's buffers and sends them in bursts: the right mode
   for a framebuffer, where plain uncached writes go one at a time. */
#define PTE_WRITE_COMBINING PTE_WRITE_THROUGH   /* PAT entry 1: see vmm_init_pat_cpu */

/* Program this CPU's page attribute table (the IA32_PAT MSR) so PAT
   entry 1 (PWT set, PCD clear) means write-combining. The other entries
   keep their power-on meaning: write-back (0), uncached-minus (2, our
   PTE_NO_CACHE), uncached (3). Every CPU must call it, with the same
   table. False if the CPU has no PAT (then PWT just means write-through). */
bool vmm_init_pat_cpu(void);

/* Change the caching of the kernel's mapping of [virt, virt + length) to
   `mode`: 0 (write-back), PTE_NO_CACHE or PTE_WRITE_COMBINING. 2 MiB pages
   wholly inside keep their size. Only for the direct map, before the
   other CPUs start (it flushes only this CPU's TLB). False if a page in
   the range is not mapped, or a split ran out of memory. */
bool vmm_set_caching(uint64_t virt, uint64_t length, uint64_t mode);

/* The caching mode of the kernel's mapping of `virt` (as above), or -1. */
int64_t vmm_caching(uint64_t virt);

void vmm_init(struct limine_memmap_response *memmap,
              struct limine_executable_address_response *kernel_address);

/* Where linker.ld puts the kernel. The kernel is position independent
   (item 75), and Limine loads it a random distance above this (KASLR). */
#define KERNEL_LINK_BASE 0xffffffff80000000ull

/* Where the kernel really is, and how far Limine moved it (0: not at all). */
uint64_t vmm_kernel_base(void);
uint64_t vmm_kernel_slide(void);

/* Every function that maps a page or changes its rights asks the policy in
   mapping.h first, and refuses (returns false, and says so in the log) what it
   does not allow. The ones for programs also refuse a frame that is not
   meant for them: its owner (pmm.h) must be PAGE_USER or a later one. */

/* How many mappings were refused. */
uint64_t vmm_refused(void);

/* Map one 4 KiB page: virtual address virt -> physical address phys.
   False if a page table could not be made (out of memory). A 2 MiB page
   of the direct map in the way is split into 4 KiB ones first. */
bool vmm_map(uint64_t virt, uint64_t phys, uint64_t flags);

/* The physical address that `virt` is mapped to, or 0 if it is not mapped. */
uint64_t vmm_translate(uint64_t virt);

/* Can the 8 bytes at this kernel address be read without a fault? It looks in
   the page tables the CPU uses now, takes no lock, and says no to addresses
   of programs: for code that follows pointers which may be broken. */
bool vmm_readable(uint64_t virt);

/* Is `virt` on a page that user mode may access? With `writable`, the
   page must also be one that user mode may write to. */
bool vmm_is_user_page(uint64_t virt, bool writable);

/* ---- Address spaces ----
   An address space is named by the physical address of its top-level
   table, the value that goes in CR3. */

/* The kernel's own address space. */
uint64_t vmm_kernel_space(void);

/* A new address space: an empty user half and the shared kernel half. 0 if out of memory. */
uint64_t vmm_create_address_space(void);

/* Free an address space and every user page in it. It must not be loaded. */
void vmm_free_address_space(uint64_t space);

/* vmm_map and vmm_translate for a user address space. */
bool vmm_map_user(uint64_t space, uint64_t virt, uint64_t phys, uint64_t flags);

/* Map a 2 MiB page (both addresses 2 MiB aligned) in a user address
   space, where nothing is mapped yet. False if it cannot be. */
bool vmm_map_user_huge(uint64_t space, uint64_t virt, uint64_t phys, uint64_t flags);

/* If a 2 MiB page is mapped at `virt` (2 MiB aligned), remove it and
   return its first frame (it has 512); else 0. No TLB flush. */
uint64_t vmm_unmap_user_huge(uint64_t space, uint64_t virt);

/* Split every 2 MiB page that overlaps [start, end) into 4 KiB pages, so
   they can be changed one by one (mprotect, munmap). False if out of
   memory. vmm_user_pte and vmm_unmap_user also split as they go. */
bool vmm_split_user_range(uint64_t space, uint64_t start, uint64_t end);
uint64_t vmm_translate_user(uint64_t space, uint64_t virt);

/* Remove the mapping for one page, and return the physical address it
   pointed to. Only this CPU's TLB forgets it: other CPUs need a TLB
   shootdown (tlb.h, step 38). */
uint64_t vmm_unmap(uint64_t virt);

/* The same in a program's address space (step 44). No TLB flush: the
   caller flushes once for all the pages it unmapped. Returns 0 if the
   page was not mapped. */
uint64_t vmm_unmap_user(uint64_t space, uint64_t virt);

/* The page table entry for `virt` in a program's address space, if the
   page is mapped; NULL if not (or if a 2 MiB page there could not be
   split for lack of memory). To look at it, and to clear its accessed and
   dirty bits; anything else goes through the two functions below. */
uint64_t *vmm_user_pte(uint64_t space, uint64_t virt);

/* Give the page mapped at `virt` new rights (PTE_ flags). It keeps its frame,
   and a copy-on-write page stays read-only until it is copied. True if no page
   is there. False if the policy refuses. Flush the TLB yourself. */
bool vmm_protect_user(uint64_t space, uint64_t virt, uint64_t flags);

/* End a copy-on-write: the page at `virt`, whose entry is *pte, becomes
   writable, in frame `phys`. False if the policy refuses. Flush the TLB
   yourself. */
bool vmm_make_writable(uint64_t *pte, uint64_t virt, uint64_t phys);

/* The 4 KiB entry for `virt`, present or not (a swapped-out page has
   one), without making tables or splitting a 2 MiB page: NULL if there
   is no page table there, or a 2 MiB page is. */
uint64_t *vmm_user_entry(uint64_t space, uint64_t virt);

/* fork: a new address space with the same user pages as `space`. Pages
   are shared, not copied: private writable ones become copy-on-write in
   both (PTE_COW). The caller flushes `space`'s TLB entries, since its own
   pages just became read-only. 0 if out of memory. */
uint64_t vmm_fork_address_space(uint64_t space);

/* A frame of a module's code or constants: with `on`, it cannot be written
   through the direct map any more, and its owner is PAGE_MODULE. Without, it
   is an ordinary page of the kernel again, as it must be before it is freed.
   Every CPU knows when this returns. One caller at a time (module.c's lock).
   False if out of memory, which only `on` can be. */
bool vmm_protect_module_page(uint64_t phys, bool on);

/* Go through all of the kernel's page tables and check every page against
   the policy. Also counts what is writable although it is the kernel's own
   code or constants, seen at another address. */
struct vmm_audit {
    uint64_t pages;                 /* mapped pages, in 4 KiB */
    uint64_t writable, executable;
    uint64_t bad;                   /* pages that the policy does not allow */
    uint64_t bad_address;           /* the first of them */
};
void vmm_audit(struct vmm_audit *out);
