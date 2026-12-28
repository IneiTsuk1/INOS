#include <stdbool.h>
#include "vmm.h"
#include "mapping.h"
#include "swap.h"
#include "memory.h"
#include "pmm.h"
#include "tlb.h"
#include "string.h"
#include "print.h"
#include "panic.h"
#include "cpu_features.h"
#include "user.h"

/* Bits 12-51 of an entry hold the physical address of the next table or page. */
#define PTE_ADDRESS_MASK 0x000FFFFFFFFFF000ull

/* Section boundaries, defined in linker.ld. Only their addresses matter. */
extern char kernel_start[], text_start[], text_end[];
extern char rodata_start[], rodata_end[], data_start[], kernel_end[];

static uint64_t *pml4;          /* the top-level table, reached through the HHDM */
static uint64_t pml4_phys;      /* its physical address, for CR3                 */
static uint64_t nx_flag;        /* PTE_NO_EXECUTE if the CPU supports it, else 0 */

#define HUGE_SIZE (512ull * PAGE_SIZE)     /* 2 MiB: one page directory entry */

/* Turn a 2 MiB entry into a page table of 512 4 KiB entries with the same
   frames and rights, so one of them can change. The translation stays the
   same, so no TLB flush is needed yet. False if out of memory. */
static bool split_huge(uint64_t *entry) {
    uint64_t frame = pmm_alloc_page_for(PAGE_TABLE);
    if (frame == 0) return false;
    uint64_t *pt = phys_to_virt(frame);
    uint64_t base = *entry & PTE_ADDRESS_MASK & ~(HUGE_SIZE - 1);
    uint64_t flags = *entry & ~(PTE_ADDRESS_MASK | PTE_HUGE);
    for (int i = 0; i < 512; i++) pt[i] = (base + (uint64_t)i * PAGE_SIZE) | flags;
    /* Upper levels are permissive; the last level decides the real rights. */
    __atomic_store_n(entry, frame | PTE_PRESENT | PTE_WRITABLE | PTE_USER, __ATOMIC_RELEASE);
    return true;
}

/* The table that entry `index` of `table` points to. With `create`, a
   missing table is made, and a 2 MiB page in the way is split; NULL then
   means out of memory. Without, NULL means there is no table there (or a
   2 MiB page is). */
static uint64_t *next_table(uint64_t *table, uint64_t index, bool create) {
    uint64_t entry = table[index];
    if (entry & PTE_PRESENT && entry & PTE_HUGE) {
        if (!create || !split_huge(&table[index])) return NULL;
        entry = table[index];
    }
    if (!(entry & PTE_PRESENT)) {
        if (!create) return NULL;
        uint64_t frame = pmm_alloc_page_for(PAGE_TABLE);
        if (frame == 0) return NULL;
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        /* Upper levels are permissive; the last level decides the real rights. */
        table[index] = frame | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
        entry = table[index];
    }
    return phys_to_virt(entry & PTE_ADDRESS_MASK);
}

static uint64_t leaf_flags(uint64_t virt, uint64_t flags) {
    /* Kernel pages (the upper half) are the same in every address space,
       so mark them global (step 44): a CR3 load does not drop them from
       the TLB. Only invlpg, or switching CR4.PGE off and on, does. */
    if (virt >> 63) flags |= PTE_GLOBAL;
    /* A CPU without the NX bit faults on it: leave it out there. */
    if (!nx_flag) flags &= ~PTE_NO_EXECUTE;
    return flags | PTE_PRESENT;
}

static uint64_t refused;

uint64_t vmm_refused(void) {
    return __atomic_load_n(&refused, __ATOMIC_RELAXED);
}

/* Always false. A caller that asks for this has a bug: say which address, but
   do not let it fill the log. */
static bool refuse(uint64_t virt, uint64_t phys, uint64_t flags) {
    const char *name = mapping_name(virt);
    if (__atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED) <= 20) {
        kprintf_error("VMM: refused to map %p (%s) to a page of %s: %s%s%s\n", (void *)virt,
                      name ? name : "outside every region", pmm_owner_name(pmm_owner(phys)),
                      flags & PTE_USER ? "user " : "", flags & PTE_WRITABLE ? "write " : "",
                      flags & PTE_NO_EXECUTE ? "" : "execute");
    }
    return false;
}

/* May a program have these `count` frames in its address space? */
static bool for_programs(uint64_t phys, uint64_t count) {
    for (uint64_t i = 0; i < count; i++) {
        if (pmm_owner(phys + i * PAGE_SIZE) < PAGE_USER) return false;
    }
    return true;
}

/* Map one page in the address space whose top-level table is `top`.
   False if a page table could not be made (out of memory). */
static bool map_in(uint64_t *top, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *pdpt = next_table(top, (virt >> 39) & 511, true);
    uint64_t *pd   = pdpt ? next_table(pdpt, (virt >> 30) & 511, true) : NULL;
    uint64_t *pt   = pd ? next_table(pd, (virt >> 21) & 511, true) : NULL;
    if (pt == NULL) return false;
    pt[(virt >> 12) & 511] = (phys & PTE_ADDRESS_MASK) | leaf_flags(virt, flags);
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    return true;
}

/* Map 2 MiB at once: one page directory entry. Both addresses must be
   2 MiB aligned, and nothing may be mapped there yet in 4 KiB pages. */
static bool map_huge_in(uint64_t *top, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *pdpt = next_table(top, (virt >> 39) & 511, true);
    uint64_t *pd   = pdpt ? next_table(pdpt, (virt >> 30) & 511, true) : NULL;
    if (pd == NULL || (pd[(virt >> 21) & 511] & PTE_PRESENT)) return false;
    pd[(virt >> 21) & 511] = (phys & PTE_ADDRESS_MASK) | leaf_flags(virt, flags) | PTE_HUGE;
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    return true;
}

bool vmm_map(uint64_t virt, uint64_t phys, uint64_t flags) {
    if (virt < USER_SPACE_END || !mapping_allowed(virt, flags)) return refuse(virt, phys, flags);
    return map_in(pml4, virt, phys, flags);
}

bool vmm_map_user(uint64_t space, uint64_t virt, uint64_t phys, uint64_t flags) {
    if (virt >= USER_SPACE_END || !mapping_allowed(virt, flags) || !for_programs(phys, 1)) {
        return refuse(virt, phys, flags);
    }
    return map_in(phys_to_virt(space), virt, phys, flags);
}

bool vmm_map_user_huge(uint64_t space, uint64_t virt, uint64_t phys, uint64_t flags) {
    if ((virt | phys) & (HUGE_SIZE - 1)) return false;
    if (virt >= USER_SPACE_END || !mapping_allowed(virt, flags) ||
        !mapping_allowed(virt + HUGE_SIZE - 1, flags) || !for_programs(phys, 512)) {
        return refuse(virt, phys, flags);
    }
    return map_huge_in(phys_to_virt(space), virt, phys, flags);
}

/* Look up `virt` in the address space whose top-level table is `top`. */
static uint64_t translate_in(uint64_t *top, uint64_t virt) {
    uint64_t *table = top;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t entry = table[(virt >> shift) & 511];
        if (!(entry & PTE_PRESENT)) return 0;
        if (shift == 21 && (entry & PTE_HUGE)) {
            return (entry & PTE_ADDRESS_MASK & ~(HUGE_SIZE - 1)) | (virt & (HUGE_SIZE - 1));
        }
        if (shift == 12) return (entry & PTE_ADDRESS_MASK) | (virt & 0xFFF);
        table = phys_to_virt(entry & PTE_ADDRESS_MASK);
    }
    return 0;
}

uint64_t vmm_translate(uint64_t virt) {
    return translate_in(pml4, virt);
}

uint64_t vmm_translate_user(uint64_t space, uint64_t virt) {
    return translate_in(phys_to_virt(space), virt);
}

static uint64_t read_cr3(void) {
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    return cr3 & PTE_ADDRESS_MASK;
}

bool vmm_readable(uint64_t virt) {
    if ((virt & 7) || virt < 0xFFFF800000000000ull || hhdm_offset == 0) return false;
    uint64_t table = read_cr3();
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t entry = ((uint64_t *)phys_to_virt(table))[(virt >> shift) & 511];
        if (!(entry & PTE_PRESENT)) return false;
        if ((shift == 30 || shift == 21) && (entry & PTE_HUGE)) return true;    /* 1 GiB, 2 MiB */
        table = entry & PTE_ADDRESS_MASK;
    }
    return true;
}

/* ---- Caching (the PAT) ------------------------------------------------- */

#define MSR_PAT    0x277
#define PAT_UC     0x00ull         /* uncached                              */
#define PAT_WC     0x01ull         /* write-combining                       */
#define PAT_WT     0x04ull         /* write-through                         */
#define PAT_WB     0x06ull         /* write-back                            */
#define PAT_UCM    0x07ull         /* uncached, unless an MTRR says WC       */
#define CACHE_BITS (PTE_WRITE_THROUGH | PTE_NO_CACHE)

static bool have_pat;

static void write_msr(uint32_t msr, uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

bool vmm_init_pat_cpu(void) {
    if (!cpu_has.pat) return false;
    /* Entries 0-3 are picked by PWT and PCD (PAT bit clear), 4-7 again with
       the PAT bit, which we never set. Only entry 1 changes from the
       power-on table (it was write-through). */
    uint64_t pat = PAT_WB | PAT_WC << 8 | PAT_UCM << 16 | PAT_UC << 24 |
                   PAT_WB << 32 | PAT_WT << 40 | PAT_UCM << 48 | PAT_UC << 56;
    /* Intel's recipe for a new PAT: no interrupts, caches written back
       and emptied, then the TLB flushed so no old type is cached in it. */
    uint64_t flags;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    __asm__ volatile ("wbinvd" ::: "memory");
    write_msr(MSR_PAT, pat);
    __asm__ volatile ("wbinvd" ::: "memory");
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) : : "memory");
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 & (1u << 7)) {                       /* global pages survive a CR3 load: toggle PGE */
        __asm__ volatile ("mov %0, %%cr4; mov %1, %%cr4" : : "r"(cr4 & ~(1ull << 7)), "r"(cr4) : "memory");
    }
    if (flags & (1u << 9)) __asm__ volatile ("sti");
    have_pat = cpu_on.pat = true;
    return true;
}

/* The entry that maps `virt` in the kernel's tables: a 4 KiB one, or a
   2 MiB one (then *huge is set). NULL if it is not mapped. */
static uint64_t *kernel_leaf(uint64_t virt, bool *huge) {
    uint64_t *pdpt = next_table(pml4, (virt >> 39) & 511, false);
    uint64_t *pd = pdpt ? next_table(pdpt, (virt >> 30) & 511, false) : NULL;
    if (pd == NULL) return NULL;
    uint64_t *entry = &pd[(virt >> 21) & 511];
    if (!(*entry & PTE_PRESENT)) return NULL;
    if (*entry & PTE_HUGE) {
        *huge = true;
        return entry;
    }
    *huge = false;
    uint64_t *pt = phys_to_virt(*entry & PTE_ADDRESS_MASK);
    entry = &pt[(virt >> 12) & 511];
    return (*entry & PTE_PRESENT) ? entry : NULL;
}

bool vmm_set_caching(uint64_t virt, uint64_t length, uint64_t mode) {
    if ((mode & ~CACHE_BITS) != 0 || (mode == PTE_WRITE_COMBINING && !have_pat)) return false;
    uint64_t end = virt + length;
    for (uint64_t page = virt & ~(uint64_t)(PAGE_SIZE - 1); page < end;) {
        bool huge;
        uint64_t *entry = kernel_leaf(page, &huge);
        if (entry == NULL) return false;
        if (huge && ((page & (HUGE_SIZE - 1)) != 0 || end - page < HUGE_SIZE)) {
            if (!split_huge(entry)) return false;   /* only part of it changes */
            continue;
        }
        *entry = (*entry & ~CACHE_BITS) | mode;
        __asm__ volatile ("invlpg (%0)" : : "r"(page) : "memory");
        page += huge ? HUGE_SIZE : PAGE_SIZE;
    }
    __asm__ volatile ("wbinvd" ::: "memory");      /* no old cached copies of the range */
    return true;
}

int64_t vmm_caching(uint64_t virt) {
    bool huge;
    uint64_t *entry = kernel_leaf(virt, &huge);
    return entry ? (int64_t)(*entry & CACHE_BITS) : -1;
}

bool vmm_is_user_page(uint64_t virt, bool writable) {
    /* Check the address space that is loaded now: the calling program's. */
    uint64_t *table = phys_to_virt(read_cr3());
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t entry = table[(virt >> shift) & 511];
        if (!(entry & PTE_PRESENT) || !(entry & PTE_USER)) return false;
        if (writable && !(entry & PTE_WRITABLE)) return false;   /* every level must allow it */
        if (shift == 12 || (shift == 21 && (entry & PTE_HUGE))) return true;
        table = phys_to_virt(entry & PTE_ADDRESS_MASK);
    }
    return false;
}

/* Free a page table and, below it, every table and page it points to.
   `level` is 3 for a PDPT, 2 for a page directory, 1 for a page table. */
static void free_table(uint64_t table_phys, int level) {
    uint64_t *table = phys_to_virt(table_phys);
    for (int i = 0; i < 512; i++) {
        if (!(table[i] & PTE_PRESENT)) {
            if (level == 1 && (table[i] & PTE_SWAP)) swap_slot_put(table[i]);   /* a page in swap */
            continue;
        }
        uint64_t next = table[i] & PTE_ADDRESS_MASK;
        if (level == 2 && (table[i] & PTE_HUGE)) {
            /* A 2 MiB page: 512 frames, each its own to free (never shared:
               fork splits these first). */
            next &= ~(HUGE_SIZE - 1);
            for (uint64_t k = 0; k < 512; k++) pmm_page_put(next + k * PAGE_SIZE);
        } else if (level > 1) {
            free_table(next, level - 1);
        } else {
            pmm_page_put(next);                     /* a user page: maybe shared (fork) */
        }
    }
    pmm_free_page(table_phys);
}

uint64_t vmm_kernel_space(void) {
    return pml4_phys;
}

uint64_t vmm_create_address_space(void) {
    uint64_t space = pmm_alloc_page_for(PAGE_TABLE);
    if (space == 0) return 0;
    uint64_t *top = phys_to_virt(space);
    /* Lower half (0-255): empty, for the program. Upper half (256-511):
       the very same tables as the kernel's, so the kernel is everywhere. */
    for (int i = 0; i < 256; i++) top[i] = 0;
    for (int i = 256; i < 512; i++) top[i] = pml4[i];
    return space;
}

void vmm_free_address_space(uint64_t space) {
    uint64_t *top = phys_to_virt(space);
    for (int i = 0; i < 256; i++) {                 /* only the lower half is the program's */
        if (top[i] & PTE_PRESENT) free_table(top[i] & PTE_ADDRESS_MASK, 3);
    }
    pmm_free_page(space);
}

/* Walk to the page table for `virt` in a user address space without
   making tables, splitting a 2 MiB page on the way. NULL if there is no
   table (or no memory to split one). */
static uint64_t *user_pt(uint64_t space, uint64_t virt) {
    uint64_t *pdpt = next_table(phys_to_virt(space), (virt >> 39) & 511, false);
    uint64_t *pd = pdpt ? next_table(pdpt, (virt >> 30) & 511, false) : NULL;
    if (pd == NULL) return NULL;
    uint64_t *entry = &pd[(virt >> 21) & 511];
    if ((*entry & PTE_PRESENT) && (*entry & PTE_HUGE) && !split_huge(entry)) return NULL;
    return next_table(pd, (virt >> 21) & 511, false);
}

uint64_t *vmm_user_pte(uint64_t space, uint64_t virt) {
    uint64_t *pt = user_pt(space, virt);
    if (pt == NULL) return NULL;
    uint64_t *pte = &pt[(virt >> 12) & 511];
    return (*pte & PTE_PRESENT) ? pte : NULL;
}

bool vmm_protect_user(uint64_t space, uint64_t virt, uint64_t flags) {
    uint64_t *pte = vmm_user_pte(space, virt);
    if (pte == NULL) return true;
    uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE), new;
    do {
        /* The dirty bit stays: a shared file mapping must still be written
           back. The CPU may set it right now (another thread writes). */
        new = (old & (PTE_ADDRESS_MASK | PTE_COW | PTE_ACCESSED | PTE_DIRTY)) | leaf_flags(virt, flags);
        if (old & PTE_COW) new &= ~PTE_WRITABLE;
        uint64_t was = nx_flag ? old : old | PTE_NO_EXECUTE;    /* no NX bit: unknown */
        if (!mapping_change_allowed(virt, was, flags)) return refuse(virt, old & PTE_ADDRESS_MASK, flags);
    } while (!__atomic_compare_exchange_n(pte, &old, new, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
}

bool vmm_make_writable(uint64_t *pte, uint64_t virt, uint64_t phys) {
    uint64_t flags = (*pte & ~(PTE_ADDRESS_MASK | PTE_COW)) | PTE_WRITABLE;
    uint64_t asked = nx_flag ? flags : flags | PTE_NO_EXECUTE;
    if (virt >= USER_SPACE_END || !mapping_allowed(virt, asked) || !for_programs(phys, 1)) {
        return refuse(virt, phys, asked);
    }
    __atomic_store_n(pte, phys | flags, __ATOMIC_RELEASE);
    return true;
}

uint64_t *vmm_user_entry(uint64_t space, uint64_t virt) {
    uint64_t *pdpt = next_table(phys_to_virt(space), (virt >> 39) & 511, false);
    uint64_t *pd = pdpt ? next_table(pdpt, (virt >> 30) & 511, false) : NULL;
    uint64_t *pt = pd ? next_table(pd, (virt >> 21) & 511, false) : NULL;
    return pt ? &pt[(virt >> 12) & 511] : NULL;
}

uint64_t vmm_unmap_user_huge(uint64_t space, uint64_t virt) {
    uint64_t *pdpt = next_table(phys_to_virt(space), (virt >> 39) & 511, false);
    uint64_t *pd = pdpt ? next_table(pdpt, (virt >> 30) & 511, false) : NULL;
    if (pd == NULL) return 0;
    uint64_t *entry = &pd[(virt >> 21) & 511];
    if (!(*entry & PTE_PRESENT) || !(*entry & PTE_HUGE)) return 0;
    uint64_t phys = *entry & PTE_ADDRESS_MASK & ~(HUGE_SIZE - 1);
    *entry = 0;
    return phys;
}

bool vmm_split_user_range(uint64_t space, uint64_t start, uint64_t end) {
    start &= ~(HUGE_SIZE - 1);
    for (uint64_t virt = start; virt < end && virt >= start; virt += HUGE_SIZE) {
        uint64_t *pdpt = next_table(phys_to_virt(space), (virt >> 39) & 511, false);
        uint64_t *pd = pdpt ? next_table(pdpt, (virt >> 30) & 511, false) : NULL;
        if (pd == NULL) continue;
        uint64_t *entry = &pd[(virt >> 21) & 511];
        if ((*entry & PTE_PRESENT) && (*entry & PTE_HUGE) && !split_huge(entry)) return false;
    }
    return true;
}

/* Copy one level of a program's page tables for fork. `level` is 3 for a
   PDPT, 2 for a page directory, 1 for a page table. False if out of
   memory (what was copied so far is in `to`, and frees with it). */
static bool fork_table(uint64_t *from, uint64_t *to, int level) {
    for (int i = 0; i < 512; i++) {
        if ((from[i] & PTE_PRESENT) && level == 2 && (from[i] & PTE_HUGE)) {
            /* A 2 MiB page: copy-on-write works page by page, so split it
               (the parent keeps the same frames, now in 4 KiB entries). */
            if (!split_huge(&from[i])) return false;
        }
        uint64_t entry = from[i];
        if (level == 1 && !(entry & PTE_PRESENT) && (entry & PTE_SWAP)) {
            /* A page in swap: both now have it there. Whichever touches
               it first reads its own copy back (vm_fault). */
            swap_slot_dup(entry);
            to[i] = entry;
            continue;
        }
        if (!(entry & PTE_PRESENT)) continue;
        if (level == 1) {
            /* A page: both now map it. Private writable pages become
               read-only in both, marked copy-on-write: the first to write
               gets its own copy (vm_fault). MAP_SHARED pages stay writable:
               writes are meant to be seen by both. */
            if ((entry & PTE_WRITABLE) && !(entry & PTE_SHARED)) {
                entry = (entry & ~PTE_WRITABLE) | PTE_COW;
                from[i] = entry;
            }
            pmm_page_share(entry & PTE_ADDRESS_MASK);
            to[i] = entry;
            continue;
        }
        uint64_t frame = pmm_alloc_page_for(PAGE_TABLE);
        if (frame == 0) return false;
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        to[i] = frame | (entry & ~PTE_ADDRESS_MASK);
        if (!fork_table(phys_to_virt(entry & PTE_ADDRESS_MASK), phys_to_virt(frame), level - 1)) {
            return false;
        }
    }
    return true;
}

uint64_t vmm_fork_address_space(uint64_t space) {
    uint64_t child = vmm_create_address_space();
    if (child == 0) return 0;
    uint64_t *from = phys_to_virt(space), *to = phys_to_virt(child);
    for (int i = 0; i < 256; i++) {
        if (!(from[i] & PTE_PRESENT)) continue;
        uint64_t frame = pmm_alloc_page_for(PAGE_TABLE);
        if (frame == 0) {
            vmm_free_address_space(child);
            return 0;
        }
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        to[i] = frame | (from[i] & ~PTE_ADDRESS_MASK);
        if (!fork_table(phys_to_virt(from[i] & PTE_ADDRESS_MASK), phys_to_virt(frame), 3)) {
            vmm_free_address_space(child);
            return 0;
        }
    }
    return child;
}

uint64_t vmm_unmap(uint64_t virt) {
    uint64_t *pdpt = next_table(pml4, (virt >> 39) & 511, false);
    uint64_t *pd   = pdpt ? next_table(pdpt, (virt >> 30) & 511, false) : NULL;
    uint64_t *pt   = pd ? next_table(pd, (virt >> 21) & 511, false) : NULL;
    if (pt == NULL) return 0;
    uint64_t old = pt[(virt >> 12) & 511];
    pt[(virt >> 12) & 511] = 0;
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    return (old & PTE_PRESENT) ? (old & PTE_ADDRESS_MASK) : 0;
}

uint64_t vmm_unmap_user(uint64_t space, uint64_t virt) {
    uint64_t *pt = user_pt(space, virt);
    if (pt == NULL) return 0;
    uint64_t old = pt[(virt >> 12) & 511];
    pt[(virt >> 12) & 511] = 0;
    if (!(old & PTE_PRESENT) && (old & PTE_SWAP)) swap_slot_put(old);   /* it was in swap */
    return (old & PTE_PRESENT) ? (old & PTE_ADDRESS_MASK) : 0;
}

/* Map the kernel's pages from `start` to `end` with the given rights. */
static void map_kernel_range(char *start, char *end, uint64_t flags,
                             struct limine_executable_address_response *ka) {
    for (uint64_t virt = (uint64_t)start; virt < (uint64_t)end; virt += PAGE_SIZE) {
        uint64_t phys = virt - ka->virtual_base + ka->physical_base;
        if (!vmm_map(virt, phys, flags)) {
            panic("VMM: out of memory for the kernel's page tables");
        }
    }
}

static uint64_t huge_mapped, small_mapped;      /* direct map: how it was built */

static uint64_t read_msr(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static uint64_t kernel_base = KERNEL_LINK_BASE;

uint64_t vmm_kernel_base(void) {
    return kernel_base;
}

uint64_t vmm_kernel_slide(void) {
    return kernel_base - KERNEL_LINK_BASE;
}

/* ---- The kernel's code, seen through the direct map ----------------------- */

static uint64_t image_phys;         /* where the kernel is in RAM */

/* Is this frame part of the kernel's code or constants? */
static bool is_kernel_text(uint64_t phys) {
    uint64_t virt = phys - image_phys + kernel_base;
    return phys >= image_phys && ((virt >= (uint64_t)text_start && virt < (uint64_t)text_end) ||
                                  (virt >= (uint64_t)rodata_start && virt < (uint64_t)rodata_end));
}

/* The direct map shows all of RAM, so also the kernel's code and constants,
   writable: a stray write there would change the code as surely as one to its
   own address. Make those pages read-only too. False if out of memory. */
static bool protect_alias(char *start, char *end) {
    for (uint64_t virt = (uint64_t)start; virt < (uint64_t)end; virt += PAGE_SIZE) {
        bool huge;
        uint64_t *entry = kernel_leaf(virt - kernel_base + image_phys + hhdm_offset, &huge);
        if (entry == NULL) continue;            /* not in the direct map at all */
        if (huge) {
            if (!split_huge(entry)) return false;
            entry = kernel_leaf(virt - kernel_base + image_phys + hhdm_offset, &huge);
        }
        *entry &= ~PTE_WRITABLE;
    }
    return true;
}

bool vmm_protect_module_page(uint64_t phys, bool on) {
    uint64_t virt = phys + hhdm_offset;
    bool huge;
    uint64_t *entry = kernel_leaf(virt, &huge);
    if (entry == NULL) return false;
    if (huge && on) {
        if (!split_huge(entry)) return false;
        entry = kernel_leaf(virt, &huge);
    }
    /* Not split: it never was protected, so it is writable. */
    if (!huge) {
        if (on) __atomic_fetch_and(entry, ~PTE_WRITABLE, __ATOMIC_RELAXED);
        else __atomic_fetch_or(entry, PTE_WRITABLE, __ATOMIC_RELAXED);
        tlb_shootdown(virt, virt + PAGE_SIZE);
    }
    pmm_set_owner(phys, 1, on ? PAGE_MODULE : PAGE_KERNEL);
    return true;
}

/* May nobody write to this frame, at whatever address? */
static bool is_read_only(uint64_t phys) {
    return is_kernel_text(phys) || pmm_owner(phys) == PAGE_MODULE;
}

/* One present entry of the last level, for vmm_audit. */
static void audit_leaf(struct vmm_audit *a, uint64_t virt, uint64_t entry, uint64_t pages) {
    if (!nx_flag) entry |= PTE_NO_EXECUTE;      /* the CPU cannot do it: nothing to check */
    bool ok = true;
    uint64_t phys = entry & PTE_ADDRESS_MASK & ~(pages * PAGE_SIZE - 1);
    a->pages += pages;
    if (entry & PTE_WRITABLE) a->writable += pages;
    if (!(entry & PTE_NO_EXECUTE)) a->executable += pages;
    for (uint64_t i = 0; ok && i < pages; i += pages == 1 ? 1 : 511) {      /* a big page: both its ends */
        ok = mapping_allowed(virt + i * PAGE_SIZE, entry & ~PTE_COW);
    }
    for (uint64_t i = 0; ok && (entry & PTE_WRITABLE) && i < pages; i++) ok = !is_read_only(phys + i * PAGE_SIZE);
    if (ok) return;
    if (a->bad++ == 0) a->bad_address = virt;
}

/* The kernel's page tables only ever get new tables, never lose one, so they
   can be read while other CPUs map and unmap. */
static void audit_table(struct vmm_audit *a, uint64_t *table, uint64_t base, int shift) {
    for (int i = shift == 39 ? 256 : 0; i < 512; i++) {
        uint64_t entry = __atomic_load_n(&table[i], __ATOMIC_ACQUIRE);
        uint64_t virt = base | (uint64_t)i << shift;
        if (shift == 39) virt |= 0xFFFFull << 48;       /* the upper half */
        if (!(entry & PTE_PRESENT)) continue;
        if (shift == 12) audit_leaf(a, virt, entry, 1);
        else if (shift == 21 && (entry & PTE_HUGE)) audit_leaf(a, virt, entry & ~PTE_HUGE, 512);
        else audit_table(a, phys_to_virt(entry & PTE_ADDRESS_MASK), virt, shift - 9);
    }
}

void vmm_audit(struct vmm_audit *out) {
    memset(out, 0, sizeof(*out));
    audit_table(out, pml4, 0, 39);
}

void vmm_init(struct limine_memmap_response *memmap,
              struct limine_executable_address_response *ka) {
    kernel_base = ka->virtual_base;
    image_phys = ka->physical_base;
    mapping_init();
    /* Limine turns on the NX feature (bit 11 of the EFER register) if the CPU has it. */
    nx_flag = (read_msr(0xC0000080) & (1 << 11)) ? PTE_NO_EXECUTE : 0;
    cpu_on.nx = nx_flag != 0;

    pml4_phys = pmm_alloc_page_for(PAGE_TABLE);
    pml4 = phys_to_virt(pml4_phys);
    memset(pml4, 0, PAGE_SIZE);

    /* 1. The kernel itself, each part with only the rights it needs. */
    map_kernel_range(kernel_start, text_start, PTE_WRITABLE | PTE_NO_EXECUTE, ka); /* Limine requests */
    map_kernel_range(text_start, text_end, 0, ka);                                 /* code: read + run */
    map_kernel_range(rodata_start, rodata_end, PTE_NO_EXECUTE, ka);               /* constants: read  */
    map_kernel_range(data_start, kernel_end, PTE_WRITABLE | PTE_NO_EXECUTE, ka);   /* data: read+write */

    /* 2. The higher half direct map, for every region we may need to reach. */
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_RESERVED || e->type == LIMINE_MEMMAP_BAD_MEMORY) {
            continue;
        }
        uint64_t start = align_down(e->base);
        uint64_t end = align_up(e->base + e->length);
        /* (Long mode always has 2 MiB pages: bit 7 of a directory entry.)
           2 MiB pages wherever a whole aligned 2 MiB lies in the region
           (most of RAM): 512 times fewer entries, one TLB entry each. Only
           inside one region, so device memory next to RAM never ends up
           inside a big page with the wrong caching. Pieces at the edges
           take 4 KiB pages. */
        for (uint64_t phys = start; phys < end;) {
            bool ok;
            /* Limine may put the direct map anywhere (it randomises it
               along with the kernel): a big page also needs its virtual
               address aligned. */
            if ((phys & (HUGE_SIZE - 1)) == 0 && (hhdm_offset & (HUGE_SIZE - 1)) == 0 &&
                end - phys >= HUGE_SIZE) {
                ok = map_huge_in(pml4, phys + hhdm_offset, phys, PTE_WRITABLE | PTE_NO_EXECUTE);
                if (ok) {
                    phys += HUGE_SIZE;
                    huge_mapped++;
                    continue;
                }
            }
            ok = vmm_map(phys + hhdm_offset, phys, PTE_WRITABLE | PTE_NO_EXECUTE);
            if (!ok) {
                panic("VMM: out of memory for the direct map");
            }
            phys += PAGE_SIZE;
            small_mapped++;
        }
    }

    if (!protect_alias(text_start, text_end) || !protect_alias(rodata_start, rodata_end)) {
        panic("VMM: out of memory for the direct map");
    }

    /* 3. Create every upper-half PDPT now. Each process copies these 256
       entries, so a kernel mapping added later (heap growth, a device)
       lands in a table that every address space already shares. */
    for (int i = 256; i < 512; i++) {
        if (next_table(pml4, i, true) == NULL) panic("VMM: out of memory for the upper half's page tables");
    }

    /* 4. Switch: from the next instruction on, the CPU uses our tables. */
    __asm__ volatile ("mov %0, %%cr3" : : "r"(pml4_phys) : "memory");
    kprintf("VMM: now using our own page tables (PML4 at %p); direct map in %lu 2 MiB and "
            "%lu 4 KiB pages\n", (void *)pml4_phys, huge_mapped, small_mapped);
}
