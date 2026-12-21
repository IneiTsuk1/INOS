#include "elf.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "user.h"
#include "string.h"
#include "print.h"

/* Is the ELF header something we can run? */
static bool header_ok(const struct elf_header *h, size_t size) {
    if (size < sizeof(*h)) return false;
    if (memcmp(h->ident, "\x7F" "ELF", 4) != 0) return false;
    if (h->ident[4] != 2 || h->ident[5] != 1) return false;   /* 64-bit, little-endian */
    if (h->type != 2 || h->machine != 0x3E) return false;     /* executable, x86-64    */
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

/* Map fresh, zeroed user pages for [start, end) if they are not mapped yet. */
static bool map_segment(uint64_t space, uint64_t start, uint64_t end, uint64_t flags) {
    for (uint64_t page = align_down(start); page < end; page += PAGE_SIZE) {
        if (vmm_translate_user(space, page)) continue;   /* shared with the previous segment */
        uint64_t frame = pmm_alloc();
        if (frame == 0) return false;
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        vmm_map_user(space, page, frame, flags | PTE_USER);
    }
    return true;
}

/* Copy bytes into user pages through the HHDM, one page at a time.
   (The address space is not loaded, and the pages may be read-only,
   so we cannot simply write to `virt`.) */
static void copy_to_user(uint64_t space, uint64_t virt, const uint8_t *source, uint64_t length) {
    while (length > 0) {
        uint64_t in_page = PAGE_SIZE - (virt % PAGE_SIZE);
        uint64_t chunk = length < in_page ? length : in_page;
        memcpy(phys_to_virt(vmm_translate_user(space, virt)), source, chunk);
        virt += chunk;
        source += chunk;
        length -= chunk;
    }
}

bool elf_load(uint64_t space, const uint8_t *file, size_t size, uint64_t *entry) {
    const struct elf_header *h = (const struct elf_header *)file;
    if (!header_ok(h, size)) {
        kprintf("ELF: not an x86-64 executable\n");
        return false;
    }

    const struct elf_program_header *ph = (const struct elf_program_header *)(file + h->phoff);
    const char *problem = layout_problem(h, ph);
    if (problem) {
        kprintf("ELF: %s\n", problem);
        return false;
    }
    for (int i = 0; i < h->phnum; i++) {
        const struct elf_program_header *p = &ph[i];
        if (p->type != PT_LOAD) continue;

        /* Never trust a file: check every number before using it. */
        if (p->memsz < p->filesz || p->offset > size || size - p->offset < p->filesz ||
            p->vaddr < USER_CODE_START || p->vaddr + p->memsz < p->vaddr ||
            p->vaddr + p->memsz > USER_STACK_LOWEST) {        /* step 41 */
            kprintf("ELF: segment %d is invalid\n", i);
            return false;
        }

        uint64_t flags = 0;
        if (p->flags & PF_W) flags |= PTE_WRITABLE;
        if (!(p->flags & PF_X)) flags |= PTE_NO_EXECUTE;
        if (!map_segment(space, p->vaddr, p->vaddr + p->memsz, flags)) {
            kprintf("ELF: out of memory\n");
            return false;
        }
        /* The pages start zeroed, so the part after filesz (.bss) is already 0. */
        copy_to_user(space, p->vaddr, file + p->offset, p->filesz);
    }
    *entry = h->entry;
    return true;
}
