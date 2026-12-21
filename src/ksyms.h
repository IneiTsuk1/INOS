#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The kernel's own function names, for the profiler and crash reports.

   Limine hands us the kernel's ELF file as it was on the disk, and that
   file still has its symbol table (.symtab): the start, size and name of
   every function. ksyms_init keeps the functions, sorted by address, and
   ksyms_lookup turns an address back into "function+offset". */

/* Read the symbol table of the kernel file Limine loaded. Needs the heap.
   Returns how many functions it found (0 if none). */
int ksyms_init(const void *elf_file, uint64_t size);

/* The function that contains `address`, or NULL. *offset is how far into
   it the address is, and *start where it starts (either may be NULL). */
const char *ksyms_lookup(uint64_t address, uint64_t *start, uint64_t *offset);
