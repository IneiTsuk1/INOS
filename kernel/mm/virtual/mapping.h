#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The page-mapping policy: what each part of the address space may be.

       region                    read  write       execute
       kernel code               yes   no          yes
       kernel constants          yes   no          no
       kernel data, heap, stacks yes   yes         no
       direct map of RAM         yes   yes [1]     no
       program code              yes   no          yes
       program data, heap, stack yes   yes         no
       shared memory, graphics   yes   by its owner [2]  no

   [1] except the frames that hold the kernel's code and constants, which are
       read-only there too (vmm_init).
   [2] whoever has only a read-only descriptor cannot make it writable
       (vm_mprotect).

   The functions that map pages (vmm.c) ask here every time, whoever calls
   them, so a mistake in a caller cannot make a page both writable and
   executable, or show a kernel page to a program. The system calls ask
   first, to answer with an error. */

/* Learn where the kernel and the direct map are. Before the first mapping. */
void mapping_init(void);

/* Let kernel modules have [start, end), part of the kernel's half where no
   other region is: a page there may be code, or data, never both. The code of
   a module is written first and made executable afterwards, with a second
   vmm_map. Once; false if the area is not free. */
bool mapping_allow_modules(uint64_t start, uint64_t end);

/* May a page at `virt` have these PTE_ flags? PTE_COW is not counted as
   writable: the page is not, until it has been copied. */
bool mapping_allowed(uint64_t virt, uint64_t flags);

/* May a page that is mapped with flags `old` be changed to `new`? What
   could be written never becomes executable, and the other way round. */
bool mapping_change_allowed(uint64_t virt, uint64_t old, uint64_t new);

/* What is at `virt`: "kernel code", "stack" ...; NULL outside every region. */
const char *mapping_name(uint64_t virt);

/* The regions, for lists: false after the last one. */
struct mapping_region {
    const char *name;
    uint64_t start, end;            /* [start, end) */
    bool user;                      /* a program's */
    bool write, execute;            /* what a page may be, but never both */
};
bool mapping_region(int index, struct mapping_region *out);
