#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* The start of every ELF file. */
struct elf_header {
    uint8_t  ident[16];     /* 0x7F 'E' 'L' 'F', class, byte order, version ... */
    uint16_t type;          /* 2: an executable                                 */
    uint16_t machine;       /* 0x3E: x86-64                                     */
    uint32_t version;
    uint64_t entry;         /* where the program starts                         */
    uint64_t phoff;         /* where the program headers are in the file        */
    uint64_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;     /* size of one program header                       */
    uint16_t phnum;         /* how many program headers                         */
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

/* A program header: describes one piece (segment) of the program. */
struct elf_program_header {
    uint32_t type;          /* 1: PT_LOAD, "put this in memory"   */
    uint32_t flags;         /* 1: execute, 2: write, 4: read      */
    uint64_t offset;        /* where its bytes are in the file    */
    uint64_t vaddr;         /* where it goes in memory            */
    uint64_t paddr;
    uint64_t filesz;        /* bytes to copy from the file        */
    uint64_t memsz;         /* bytes in memory (the rest is zero) */
    uint64_t align;
};

#define PT_LOAD    1
#define PT_DYNAMIC 2
#define PT_INTERP  3            /* wants a dynamic linker: we have none */
#define ET_EXEC    2            /* fixed addresses                      */
#define ET_DYN     3            /* position independent (PIE): any base */
#define PF_X    1
#define PF_W    2

/* Check the ELF program `file` and set up its segments in the user half
   of the address space `space`, as regions of *areas (mmap.c) whose pages
   are read from the file when first touched. Only the headers are read
   here ("loader eager" reads every page now, and *loaded counts them).
   Sets *entry to the program's start. False if invalid. */
struct vfs_node;
struct vm_area;
bool elf_load(uint64_t space, const struct vfs_node *file, uint64_t *entry,
              struct vm_area **areas, uint64_t *loaded);
