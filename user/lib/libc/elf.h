/* ELF: the form of programs, shared libraries and object files. */
#pragma once
#include <stdint.h>

struct elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
#define ET_DYN       3              /* position independent: a program or a library */
#define EM_X86_64    62

/* What the kernel and the dynamic linker look at: pieces of the file, in memory. */
struct elf_program_header {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
#define PT_LOAD      1
#define PT_DYNAMIC   2
#define PT_PHDR      6
#define PT_TLS       7              /* variables that each thread has of its own */
#define PT_GNU_RELRO 0x6474E552     /* only read after the relocations */
#define PF_X 1
#define PF_W 2
#define PF_R 4

struct elf_section {
    uint32_t name, type;
    uint64_t flags, address, offset, size;
    uint32_t link, info;
    uint64_t alignment, entry_size;
};
#define SHT_SYMTAB 2
#define SHT_NOBITS 8
#define SHT_DYNSYM 11

struct elf_symbol {
    uint32_t name;
    uint8_t info, other;            /* info: the binding in the high half, the type in the low */
    uint16_t section;               /* 0: it is somewhere else */
    uint64_t value, size;
};
#define STT_NOTYPE 0
#define STT_OBJECT 1
#define STT_FUNC   2
#define STT_TLS    6
#define STB_LOCAL  0
#define STB_WEAK   2

struct elf_rela {
    uint64_t offset, info;          /* info: the symbol in the high half, the type in the low */
    int64_t addend;
};
#define R_X86_64_NONE      0
#define R_X86_64_64        1
#define R_X86_64_GLOB_DAT  6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_RELATIVE  8

/* The table that PT_DYNAMIC points at. */
struct elf_dynamic {
    int64_t tag;
    uint64_t value;
};
#define DT_NULL         0
#define DT_NEEDED       1
#define DT_PLTRELSZ     2
#define DT_STRTAB       5
#define DT_SYMTAB       6
#define DT_RELA         7
#define DT_RELASZ       8
#define DT_INIT        12
#define DT_FINI        13
#define DT_SONAME      14
#define DT_REL         17
#define DT_TEXTREL     22
#define DT_JMPREL      23
#define DT_INIT_ARRAY  25
#define DT_FINI_ARRAY  26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_RUNPATH     29
#define DT_RELR        36
#define DT_GNU_HASH    0x6FFFFEF5
