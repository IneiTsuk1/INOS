#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The kernel's own function names, for the profiler and crash reports.

   Limine hands us the kernel's ELF file as it was on the disk, and that
   file still has its symbol table (.symtab): the start, size and name of
   every function. ksyms_init keeps the functions, sorted by address, and
   ksyms_lookup turns an address back into "function+offset". */

/* Read the symbol table of the kernel file Limine loaded. Needs the heap.
   `virtual_base` is where Limine put the kernel's lowest segment: with
   KASLR (item 75) that is not the address it was linked at, so every
   name is moved by the difference. Returns how many functions it found
   (0 if none). */
int ksyms_init(const void *elf_file, uint64_t size, uint64_t virtual_base);

/* Code that came later: a module's (module.c), `size` bytes from `start` on.
   It is in static memory and is read without a lock, as the functions are. If
   there is no room for another one, stack traces just end at that module. */
void ksyms_add_module(const char *name, uint64_t start, uint64_t size);
void ksyms_remove_module(uint64_t start);

/* The module whose code this address is in, or NULL. *offset is how far into it. */
const char *ksyms_module(uint64_t address, uint64_t *offset);

/* Is this address in the code of the kernel or of a module? */
bool ksyms_is_code(uint64_t address);

/* The function that contains `address`, or NULL. Takes no lock and uses no
   memory, so a panic can call it. *offset is how far into
   it the address is, and *start where it starts (either may be NULL). */
const char *ksyms_lookup(uint64_t address, uint64_t *start, uint64_t *offset);
