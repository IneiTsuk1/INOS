/* The page-mapping policy. See mapping.h. */
#include "mapping.h"
#include "kstack.h"
#include "memory.h"
#include "user.h"
#include "vmm.h"
#include "inos/abi.h"

/* Section boundaries, defined in linker.ld. Only their addresses matter. */
extern char kernel_start[], text_start[], text_end[];
extern char rodata_start[], rodata_end[], data_start[], kernel_end[];

#define REGIONS 16                  /* the last one ends the list; before it, room for the modules */
static struct mapping_region regions[REGIONS];

void mapping_init(void) {
    const struct mapping_region all[REGIONS] = {
        /*                    from                 to                     user   write  execute */
        { "program",          USER_CODE_START,     USER_HEAP_START,       true,  true,  true  },
        { "program heap",     USER_HEAP_START,     USER_HEAP_LIMIT,       true,  true,  false },
        { "program mmap",     MMAP_BASE,           MMAP_END,              true,  true,  true  },
        { "program stack",    USER_STACK_LOWEST,   USER_STACK_TOP,        true,  true,  false },
        { "time page",        INOS_VDATA_ADDRESS,  INOS_VDATA_ADDRESS + PAGE_SIZE, true, false, false },
        { "direct map",       hhdm_offset,         KERNEL_HEAP_START,     false, true,  false },
        { "kernel heap",      KERNEL_HEAP_START,   KERNEL_HEAP_END,       false, true,  false },
        { "vmalloc",          VMALLOC_START,       VMALLOC_END,           false, true,  false },
        { "TLB demo page",    TLB_DEMO_PAGE,       TLB_DEMO_PAGE + PAGE_SIZE, false, true, false },
        { "kernel stacks",    KSTACK_AREA,         KSTACK_AREA_END,       false, true,  false },
        { "boot requests",    (uint64_t)kernel_start, (uint64_t)text_start,   false, true,  false },
        { "kernel code",      (uint64_t)text_start,   (uint64_t)text_end,     false, false, true  },
        { "kernel constants", (uint64_t)rodata_start, (uint64_t)rodata_end,   false, false, false },
        { "kernel data",      (uint64_t)data_start,   (uint64_t)kernel_end,   false, true,  false },
        { 0 },
    };
    for (int i = 0; i < REGIONS; i++) regions[i] = all[i];
}

bool mapping_allow_modules(uint64_t start, uint64_t end) {
    int i = 0;
    if (start >= end || start < KERNEL_HEAP_START) return false;
    for (; regions[i].name; i++) {
        if (regions[i].start < end && start < regions[i].end) return false;
    }
    if (i >= REGIONS - 1) return false;
    regions[i] = (struct mapping_region){ NULL, start, end, false, true, true };
    /* The name last: other CPUs may be reading the list. */
    __atomic_store_n(&regions[i].name, "kernel modules", __ATOMIC_RELEASE);
    return true;
}

static const struct mapping_region *region_of(uint64_t virt) {
    for (const struct mapping_region *r = regions; __atomic_load_n(&r->name, __ATOMIC_ACQUIRE); r++) {
        if (virt >= r->start && virt < r->end) return r;
    }
    return NULL;
}

bool mapping_allowed(uint64_t virt, uint64_t flags) {
    const struct mapping_region *r = region_of(virt);
    if (r == NULL) return false;
    bool write = flags & PTE_WRITABLE, execute = !(flags & PTE_NO_EXECUTE);
    if (write && execute) return false;
    if ((write && !r->write) || (execute && !r->execute)) return false;
    if (!r->user) return !(flags & PTE_USER) && !kstack_is_guard(virt);
    /* A program's page that the program may not use (PROT_NONE) is one that
       nothing may be done with. */
    if (!(flags & PTE_USER) && (write || execute)) return false;
    return !(execute && (flags & PTE_SHARED));
}

bool mapping_change_allowed(uint64_t virt, uint64_t old, uint64_t new) {
    bool ran = !(old & PTE_NO_EXECUTE), runs = !(new & PTE_NO_EXECUTE);
    if ((!ran && runs) || (ran && (new & PTE_WRITABLE))) return false;
    return mapping_allowed(virt, new);
}

const char *mapping_name(uint64_t virt) {
    const struct mapping_region *r = region_of(virt);
    return r ? r->name : NULL;
}

bool mapping_region(int index, struct mapping_region *out) {
    if (index < 0 || index >= REGIONS || regions[index].name == NULL) return false;
    *out = regions[index];
    return true;
}
