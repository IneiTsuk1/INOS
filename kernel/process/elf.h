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

/* A section header: the finer division that linkers use. A module (module.c)
   has only these. */
struct elf_section_header {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
};

struct elf_symbol {
    uint32_t name;              /* offset in the string table */
    uint8_t info;               /* type in the low 4 bits      */
    uint8_t other;
    uint16_t shndx;             /* the section it is in, or SHN_ */
    uint64_t value, size;
};

/* A relocation: put the address of a symbol, plus `addend`, at `offset`. */
struct elf_rela {
    uint64_t offset;
    uint64_t info;              /* the symbol's number in the high half, R_X86_64_ in the low */
    int64_t addend;
};

#define SHT_SYMTAB 2
#define SHT_RELA   4
#define SHT_NOBITS 8            /* all zeros, not in the file (.bss)   */
#define SHT_REL    9            /* relocations without addend: not used on x86-64 */
#define SHF_WRITE     1
#define SHF_ALLOC     2         /* it is in memory when the code runs  */
#define SHF_EXECINSTR 4
#define SHN_UNDEF     0
#define SHN_LORESERVE 0xFF00    /* from here on: not a section's number */
#define STT_NOTYPE 0
#define STT_FUNC   2
#define R_X86_64_64    1        /* 64 bits: the address                */
#define R_X86_64_PC32  2        /* 32 bits: how far it is from here    */
#define R_X86_64_PLT32 4        /* the same, for calls                 */

#define PT_LOAD    1
#define PT_DYNAMIC 2
#define PT_INTERP  3            /* the path of its dynamic linker      */
#define ET_REL     1            /* a linker's input, and a kernel module */
#define ET_EXEC    2            /* fixed addresses                      */
#define ET_DYN     3            /* position independent (PIE): any base */
#define PF_X    1
#define PF_W    2

struct vfs_node;
struct vm_area;

/* A program that is ready to run. */
struct elf_image {
    uint64_t entry;             /* where to begin: in the dynamic linker, if it has one  */
    uint64_t program_entry;     /* where the program itself begins                       */
    uint64_t headers;           /* its program headers in its memory, or 0               */
    uint64_t header_count;
    uint64_t interpreter;       /* where the dynamic linker is, or 0                     */
    struct vm_area *areas;
    uint64_t loaded;            /* pages read already ("loader eager")                   */
};

/* Check the ELF program `file`, and the dynamic linker that it asks for
   (PT_INTERP), and set up their segments in the user half of the address
   space `space`, as regions in out->areas (mmap.c) whose pages are read from
   the file when first touched. Only the headers are read here ("loader eager"
   reads every page now). False, with nothing kept, if it is invalid. */
bool elf_load(uint64_t space, const struct vfs_node *file, struct elf_image *out);
