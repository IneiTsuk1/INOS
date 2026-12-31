#include "elf.h"
#include "heap.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "user.h"
#include "string.h"
#include "print.h"
#include "mmap.h"
#include "vfs.h"
#include "perm.h"
#include "path.h"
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
   Its own start code applies its relocations (user/start.c), or its dynamic
   linker, which gets a base of its own from INTERPRETER_BASE up. Both must
   end below the heap. */
#define PIE_BASE   USER_CODE_START
#define PIE_RANDOM (64ull * 1024 * 1024)
#define INTERPRETER_BASE   0x0A000000ull        /* 160 MiB */
_Static_assert(INTERPRETER_BASE + PIE_RANDOM < USER_HEAP_START, "the dynamic linker must fit below the heap");

struct elf_file {
    const struct vfs_node *file;
    struct elf_header h;
    struct elf_program_header ph[MAX_PHNUM];
};

/* Only the headers are read now. */
static bool read_headers(struct elf_file *e, const struct vfs_node *file) {
    e->file = file;
    int64_t length = vfs_read(file, 0, &e->h, sizeof(e->h));
    if (length < 0) {                       /* the disk, or no memory: nothing is wrong with the file */
        kprintf("ELF: the file could not be read\n");
        return false;
    }
    if (length != (int64_t)sizeof(e->h) || !header_ok(&e->h, file->size) ||
        e->h.phnum > MAX_PHNUM || (length = e->h.phnum * sizeof(e->ph[0]),
        vfs_read(file, e->h.phoff, e->ph, length) != length)) {
        kprintf("ELF: not an x86-64 executable\n");
        return false;
    }
    const char *problem = layout_problem(&e->h, e->ph);
    if (problem) kprintf("ELF: %s\n", problem);
    return problem == NULL;
}

static uint64_t pick_base(const struct elf_file *e, uint64_t lowest) {
    if (e->h.type != ET_DYN) return 0;
    return lowest + (user_aslr() ? (random_u64() & (PIE_RANDOM / PAGE_SIZE - 1)) * PAGE_SIZE : 0);
}

/* Add the segments of `e`, moved by `base`, to *list. They must be below `end`. */
static bool add_segments(const struct elf_file *e, uint64_t base, uint64_t end, struct vm_area **list) {
    uint64_t size = e->file->size;
    for (int i = 0; i < e->h.phnum; i++) {
        const struct elf_program_header *p = &e->ph[i];
        if (p->type != PT_LOAD) continue;

        /* Never trust a file: check every number before using it. */
        uint64_t vaddr = p->vaddr > UINT64_MAX - base ? 0 : p->vaddr + base;        /* 0 fails below */
        if (p->memsz < p->filesz || p->offset > size || size - p->offset < p->filesz ||
            vaddr < USER_CODE_START || vaddr + p->memsz < vaddr || vaddr + p->memsz > end) {
            kprintf("ELF: segment %d is invalid\n", i);
            return false;
        }
        uint64_t flags = 0;
        if (p->flags & PF_W) flags |= PTE_WRITABLE;
        if (!(p->flags & PF_X)) flags |= PTE_NO_EXECUTE;
        /* Its pages are read from the file when the program first touches
           them (mmap.c); the part after filesz (.bss) comes zeroed. */
        if (!vm_add_image_segment(list, e->file, vaddr, p->memsz, p->offset, p->filesz, flags)) {
            kprintf("ELF: out of memory\n");
            return false;
        }
    }
    return true;
}

/* Where the program can see its own program headers, or 0 if no segment has them. */
static uint64_t headers_address(const struct elf_file *e, uint64_t base) {
    uint64_t length = e->h.phnum * sizeof(e->ph[0]);
    for (int i = 0; i < e->h.phnum; i++) {
        const struct elf_program_header *p = &e->ph[i];
        if (p->type == PT_LOAD && e->h.phoff >= p->offset && e->h.phoff - p->offset <= p->filesz &&
            p->filesz - (e->h.phoff - p->offset) >= length) {
            return base + p->vaddr + (e->h.phoff - p->offset);
        }
    }
    return 0;
}

/* The dynamic linker that the program asks for, if it does (*wanted). The caller must be
   allowed to run that file, as if it had started it. */
static bool find_interpreter(const struct elf_file *program, struct vfs_node *file, bool *wanted) {
    *wanted = false;
    for (int i = 0; i < program->h.phnum; i++) {
        const struct elf_program_header *p = &program->ph[i];
        if (p->type != PT_INTERP) continue;
        char path[PATH_MAX];
        if (*wanted || p->filesz < 2 || p->filesz > sizeof(path) ||
            vfs_read(program->file, p->offset, path, p->filesz) != (int64_t)p->filesz ||
            path[0] != '/' || path[p->filesz - 1] != '\0') {
            kprintf("ELF: the name of its dynamic linker is invalid\n");
            return false;
        }
        *wanted = true;
        if (!vfs_find(path, file) || file->is_directory || !perm_may(file, PERM_EXEC)) {
            kprintf("ELF: cannot run its dynamic linker, %s\n", path);
            return false;
        }
    }
    return true;
}

static bool load(struct elf_file *program, struct elf_file *interpreter, struct elf_image *out) {
    struct vfs_node node;
    bool dynamic;
    if (!read_headers(program, program->file) || !find_interpreter(program, &node, &dynamic)) return false;
    uint64_t base = pick_base(program, PIE_BASE);
    if (!add_segments(program, base, dynamic ? INTERPRETER_BASE : USER_HEAP_START, &out->areas)) return false;
    out->entry = out->program_entry = program->h.entry + base;
    out->headers = headers_address(program, base);
    out->header_count = program->h.phnum;
    if (!dynamic) return true;

    if (!read_headers(interpreter, &node)) return false;
    if (interpreter->h.type != ET_DYN) {
        kprintf("ELF: its dynamic linker is not position independent\n");
        return false;
    }
    out->interpreter = pick_base(interpreter, INTERPRETER_BASE);
    out->entry = interpreter->h.entry + out->interpreter;
    return add_segments(interpreter, out->interpreter, USER_HEAP_START, &out->areas);
}

bool elf_load(uint64_t space, const struct vfs_node *file, struct elf_image *out) {
    memset(out, 0, sizeof(*out));
    struct elf_file *files = kmalloc(2 * sizeof(*files));       /* too big for the stack */
    bool ok = files != NULL;
    if (ok) {
        files[0].file = file;
        ok = load(&files[0], &files[1], out);
        kfree(files);
    }
    if (ok && !vm_load_image_now(space, out->areas, &out->loaded)) {     /* "loader eager": all now */
        kprintf("ELF: out of memory\n");
        ok = false;
    }
    if (!ok) {
        vm_free_list(out->areas);
        out->areas = NULL;
    }
    return ok;
}
