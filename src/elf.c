#include "elf.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "user.h"
#include "string.h"
#include "print.h"
#include "mmap.h"
#include "vfs.h"
#include "random.h"

/* Is the ELF header something we can run? */
static bool header_ok(const struct elf_header *h, size_t size) {
    if (size < sizeof(*h)) return false;
    if (memcmp(h->ident, "\x7F" "ELF", 4) != 0) return false;
    if (h->ident[4] != 2 || h->ident[5] != 1) return false;   /* 64-bit, little-endian */
    if ((h->type != ET_EXEC && h->type != ET_DYN) || h->machine != 0x3E) return false;   /* x86-64 */
    if (h->phentsize != sizeof(struct elf_program_header)) return false;
    if (h->phoff > size || (size - h->phoff) / sizeof(struct elf_program_header) < h->phnum) return false;
    return true;
}

/* Check how the segments fit together, before mapping any of them.
   Returns NULL if the layout is fine, or what is wrong with it. */
static const char *layout_problem(const struct elf_header *h,
                                  const struct elf_program_header *ph) {
    bool entry_found = false;
    for (int i = 0; i < h->phnum; i++) {
        const struct elf_program_header *p = &ph[i];
        if (p->type == PT_INTERP) return "it needs a dynamic linker";
        if (p->type != PT_LOAD) continue;
        if (p->vaddr + p->memsz < p->vaddr) return "a segment wraps around";
        if ((p->flags & PF_W) && (p->flags & PF_X)) return "a segment is writable and executable";
        if ((p->flags & PF_X) && h->entry >= p->vaddr && h->entry - p->vaddr < p->memsz)
            entry_found = true;
        /* Pages are mapped once, by the first segment that touches them, so two
           segments may only share a page if they want the same rights. */
        for (int j = 0; j < i; j++) {
            const struct elf_program_header *q = &ph[j];
            if (q->type != PT_LOAD) continue;
            bool share = align_down(p->vaddr) < align_up(q->vaddr + q->memsz) &&
                         align_down(q->vaddr) < align_up(p->vaddr + p->memsz);
            bool same = (p->flags & (PF_W | PF_X)) == (q->flags & (PF_W | PF_X));
            if (share && !same) return "two segments with different rights share a page";
        }
    }
    if (!entry_found) return "the entry point is not in an executable segment";
    return NULL;
}

/* The most program headers we read: plenty for our programs. */
#define MAX_PHNUM 16

/* A position-independent program (ET_DYN, linked at 0) is moved to a base
   from PIE_BASE up; with ASLR, by a random number of pages, up to PIE_RANDOM.
   Its own start code applies its relocations (user/start.c). Every program
   must end below the heap. */
#define PIE_BASE   USER_CODE_START
#define PIE_RANDOM (64ull * 1024 * 1024)

bool elf_load(uint64_t space, const struct vfs_node *file, uint64_t *entry,
              struct vm_area **areas, uint64_t *loaded) {
    /* Only the headers are read now. */
    struct elf_header h;
    struct elf_program_header ph[MAX_PHNUM];
    uint64_t size = file->size;
    if (vfs_read(file, 0, &h, sizeof(h)) != (int64_t)sizeof(h) || !header_ok(&h, size) ||
        h.phnum > MAX_PHNUM ||
        vfs_read(file, h.phoff, ph, h.phnum * sizeof(ph[0])) != (int64_t)(h.phnum * sizeof(ph[0]))) {
        kprintf("ELF: not an x86-64 executable\n");
        return false;
    }
    const char *problem = layout_problem(&h, ph);
    if (problem) {
        kprintf("ELF: %s\n", problem);
        return false;
    }
    uint64_t base = 0;
    if (h.type == ET_DYN) {
        base = PIE_BASE;
        if (user_aslr()) base += (random_u64() & (PIE_RANDOM / PAGE_SIZE - 1)) * PAGE_SIZE;
    }
    struct vm_area *list = NULL;
    for (int i = 0; i < h.phnum; i++) {
        struct elf_program_header *p = &ph[i];
        if (p->type != PT_LOAD) continue;

        /* Never trust a file: check every number before using it. */
        if (p->vaddr > UINT64_MAX - base) p->vaddr = 0;          /* fails below */
        else p->vaddr += base;
        if (p->memsz < p->filesz || p->offset > size || size - p->offset < p->filesz ||
            p->vaddr < USER_CODE_START || p->vaddr + p->memsz < p->vaddr ||
            p->vaddr + p->memsz > USER_HEAP_START) {        /* below the heap (and the stack, step 41) */
            kprintf("ELF: segment %d is invalid\n", i);
            vm_free_list(list);
            return false;
        }
        uint64_t flags = 0;
        if (p->flags & PF_W) flags |= PTE_WRITABLE;
        if (!(p->flags & PF_X)) flags |= PTE_NO_EXECUTE;
        /* Its pages are read from the file when the program first touches
           them (mmap.c); the part after filesz (.bss) comes zeroed. */
        if (!vm_add_image_segment(&list, file, p->vaddr, p->memsz, p->offset, p->filesz, flags)) {
            vm_free_list(list);
            kprintf("ELF: out of memory\n");
            return false;
        }
    }
    if (!vm_load_image_now(space, list, loaded)) {      /* "loader eager": all now */
        vm_free_list(list);
        kprintf("ELF: out of memory\n");
        return false;
    }
    *entry = h.entry + base;
    *areas = list;
    return true;
}
