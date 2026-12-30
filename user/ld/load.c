/* From a library's file to its memory. */
#include "ld.h"
#include <fcntl.h>

#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include "inos/abi.h"

#define PAGE 4096ull
#define HEADERS_MAX 16

struct library *libraries;
const char *library_path;
bool secure;

static uint64_t page_down(uint64_t x) { return x & ~(PAGE - 1); }
static uint64_t page_up(uint64_t x) { return page_down(x + PAGE - 1); }

static long map(uint64_t address, uint64_t length, int prot, int flags, int fd, uint64_t offset) {
    return __syscall6(SYS_MMAP, (long)address, (long)length, prot, flags, fd, (long)offset);
}

bool read_dynamic(struct library *l) {
    uint64_t base = l->base, name = 0, run_path = 0, relocations = 0, calls = 0;
    for (const struct elf_dynamic *d = l->dynamic; d->tag != DT_NULL; d++) {
        uint64_t v = d->value;
        switch (d->tag) {
        case DT_STRTAB:       l->strings = (const char *)(base + v); break;
        case DT_SYMTAB:       l->symbols = (const struct elf_symbol *)(base + v); break;
        case DT_GNU_HASH:     l->hash = (const uint32_t *)(base + v); break;
        case DT_RELA:         l->relocations = (const struct elf_rela *)(base + v); break;
        case DT_RELASZ:       relocations = v; break;
        case DT_JMPREL:       l->calls = (const struct elf_rela *)(base + v); break;
        case DT_PLTRELSZ:     calls = v; break;
        case DT_INIT:         l->init = (start_function)(base + v); break;
        case DT_INIT_ARRAY:   l->inits = (const start_function *)(base + v); break;
        case DT_INIT_ARRAYSZ: l->init_count = v / sizeof(start_function); break;
        case DT_FINI:         l->fini = (end_function)(base + v); break;
        case DT_FINI_ARRAY:   l->finis = (const end_function *)(base + v); break;
        case DT_FINI_ARRAYSZ: l->fini_count = v / sizeof(end_function); break;
        case DT_SONAME:       name = v; break;
        case DT_RUNPATH:      run_path = v; break;
        case DT_NEEDED:       l->need_count++; break;
        case DT_REL: case DT_RELR: case DT_TEXTREL:
            return failed(l->name, ": it was linked in a way that inos does not know", NULL);
        }
    }
    if (l->relocations) l->relocation_count = relocations / sizeof(struct elf_rela);
    if (l->calls) l->call_count = calls / sizeof(struct elf_rela);
    if (l->strings == NULL || l->symbols == NULL) return failed(l->name, ": it has no symbols", NULL);
    if (name) l->name = l->strings + name;
    if (run_path) l->run_path = l->strings + run_path;
    return true;
}

/* Is it a library that we can load? Then *span is how much room it needs. */
static bool headers_fit(const struct elf_header *h, long got, const struct elf_program_header *p, uint64_t file_size,
                        uint64_t *span) {
    if (got < (long)sizeof(*h) || memcmp(h->ident, "\x7F" "ELF\2\1", 6) != 0) return false;
    if (h->type != ET_DYN || h->machine != EM_X86_64 || h->phentsize != sizeof(*p)) return false;
    if (h->phnum > HEADERS_MAX || h->phoff != sizeof(*h)) return false;
    if (got < (long)(sizeof(*h) + h->phnum * sizeof(*p))) return false;
    *span = 0;
    for (int i = 0; i < h->phnum; i++) {
        if (p[i].type != PT_LOAD) continue;
        if (p[i].vaddr > INT32_MAX || p[i].memsz > INT32_MAX || p[i].filesz > p[i].memsz) return false;
        if (p[i].offset > file_size || p[i].filesz > file_size - p[i].offset) return false;
        if ((p[i].vaddr - p[i].offset) % PAGE != 0) return false;
        if ((p[i].flags & PF_W) && (p[i].flags & PF_X)) return false;
        if (page_down(p[i].vaddr) < *span) return false;        /* in order, and no page twice */
        *span = page_up(p[i].vaddr + p[i].memsz);
    }
    return *span != 0;
}

/* Put one segment in its place, in the room that was kept for it. */
static bool map_segment(int fd, uint64_t base, const struct elf_program_header *p) {
    int prot = (p->flags & PF_R ? PROT_READ : 0) | (p->flags & PF_W ? PROT_WRITE : 0) |
               (p->flags & PF_X ? PROT_EXEC : 0);
    uint64_t start = page_down(base + p->vaddr), file_end = base + p->vaddr + p->filesz;
    uint64_t end = page_up(base + p->vaddr + p->memsz), zeros = page_up(file_end);
    if (p->filesz == 0) zeros = start;
    else if (map(start, file_end - start, prot, MAP_PRIVATE | MAP_FIXED, fd, page_down(p->offset)) < 0) return false;
    if (p->memsz == p->filesz) return true;
    if (!(p->flags & PF_W)) return false;
    /* What the file does not have is zero: the rest of its last page, and the pages after. */
    if (zeros > file_end && p->filesz) memset((void *)file_end, 0, zeros - file_end);
    return zeros >= end || map(zeros, end - zeros, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) >= 0;
}

static bool map_library(struct library *l, int fd, uint64_t file_size) {
    struct { struct elf_header h; struct elf_program_header p[HEADERS_MAX]; } f;
    memset(&f, 0, sizeof(f));
    uint64_t span;
    if (!headers_fit(&f.h, __syscall3(SYS_READ, fd, (long)&f, sizeof(f)), f.p, file_size, &span)) {
        return failed(l->name, ": not a shared library for inos", NULL);
    }
    long base = map(0, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base < 0) return failed(l->name, ": out of memory", NULL);
    l->base = l->start = (uint64_t)base;
    l->end = l->start + span;
    for (int i = 0; i < f.h.phnum; i++) {
        const struct elf_program_header *p = &f.p[i];
        if (p->type == PT_LOAD && !map_segment(fd, l->base, p)) return failed(l->name, ": cannot be mapped", NULL);
        if (p->type == PT_TLS) return failed(l->name, ": it has __thread variables, which inos does not support", NULL);
        if (p->type == PT_DYNAMIC && p->vaddr < span) l->dynamic = (const struct elf_dynamic *)(l->base + p->vaddr);
        if (p->type == PT_GNU_RELRO && p->vaddr + p->memsz <= span) {
            l->relro_start = page_down(l->base + p->vaddr);
            l->relro_end = page_down(l->base + p->vaddr + p->memsz);
        }
    }
    if (l->dynamic == NULL) return failed(l->name, ": not a shared library for inos", NULL);
    return read_dynamic(l);
}

static const char *last_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

struct library *find_loaded(const char *name) {
    if (strchr(name, '/')) return NULL;         /* a certain file: load_file compares those */
    for (struct library *l = libraries; l; l = l->next) if (strcmp(l->name, name) == 0) return l;
    return NULL;
}

/* A file that was replaced meanwhile may have the old one's number: then the time differs. */
static bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_ino == b->st_ino && a->st_dev == b->st_dev && a->st_size == b->st_size &&
           a->st_mtime == b->st_mtime;
}

/* The file at `path`. NULL with *there false: there is none. */
static struct library *load_file(const char *path, bool *there) {
    long fd = __syscall3(SYS_OPEN, (long)path, O_RDONLY | O_CLOEXEC, 0);
    *there = fd != -ENOENT && fd != -ENOTDIR;
    if (fd < 0) {
        failed(path, *there ? ": cannot be opened" : ": not found", NULL);
        return NULL;
    }
    struct library *l = NULL;
    struct stat st;
    if (__syscall2(SYS_FSTAT, fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        failed(path, ": not a file", NULL);
        goto out;
    }
    for (struct library *o = libraries; o; o = o->next) {
        if (o->path && same_file(&o->file, &st)) {
            l = o;
            goto out;
        }
    }
    size_t length = strlen(path) + 1;
    char *kept = allocate(length);
    l = allocate(sizeof(*l));
    if (kept == NULL || l == NULL) {
        failed(path, ": out of memory", NULL);
        l = NULL;
        goto out;
    }
    memcpy(kept, path, length);
    l->path = kept;
    l->name = last_name(kept);
    l->file = st;
    if (!map_library(l, (int)fd, (uint64_t)st.st_size)) {
        if (l->start) __syscall2(SYS_MUNMAP, l->start, l->end - l->start);
        l = NULL;
        goto out;
    }
    struct library **end = &libraries;
    while (*end) end = &(*end)->next;
    *end = l;
out:
    __syscall1(SYS_CLOSE, fd);
    return l;
}

/* `name` in the folder that is the first `length` bytes of `folder`. */
static struct library *load_from(const char *folder, size_t length, const char *name, bool *there) {
    char path[256];
    size_t n = strlen(name) + 1;
    *there = false;
    if (length == 0 || length + 1 + n > sizeof(path)) return NULL;
    memcpy(path, folder, length);
    path[length] = '/';
    memcpy(path + length + 1, name, n);
    return load_file(path, there);
}

/* `name` in one of the folders in `list`, which have ':' between them. $ORIGIN at
   the start of one is the folder where l is. */
static struct library *load_from_list(const char *list, const struct library *l, const char *name, bool *there) {
    *there = false;
    while (list && *list && !*there) {
        const char *end = strchr(list, ':'), *folder = list;
        size_t length = end ? (size_t)(end - list) : strlen(list);
        list += length + (end != NULL);
        char path[256];
        if (l && strncmp(folder, "$ORIGIN", 7) == 0) {
            /* Whoever starts a set-user-id program may choose the folder: with a link. */
            size_t before = l->path && !secure ? (size_t)(last_name(l->path) - l->path) : 0;
            if (before == 0 || before + length - 7 > sizeof(path)) continue;
            memcpy(path, l->path, before);
            memcpy(path + before, folder + 7, length - 7);
            folder = path;
            length += before - 7;
        }
        struct library *found = load_from(folder, length, name, there);
        if (*there) return found;
    }
    return NULL;
}

/* For `who`, which needs it, or NULL: for dlopen. */
static struct library *load_one(const char *name, const struct library *who) {
    struct library *l = find_loaded(name);
    bool there;
    if (l) return l;
    if (strchr(name, '/')) return load_file(name, &there);
    l = load_from_list(library_path, NULL, name, &there);
    if (!there && who) l = load_from_list(who->run_path, who, name, &there);
    if (!there) l = load_from("/lib", 4, name, &there);
    if (!there) failed(name, ": no such library in /lib", library_path ? " or LD_LIBRARY_PATH" : NULL);
    return l;
}

bool load_needed(struct library *l) {
    for (; l; l = l->next) {
        if (l->need_count == 0 || l->needs) continue;
        l->needs = allocate((size_t)l->need_count * sizeof(l->needs[0]));
        if (l->needs == NULL) return failed(l->name, ": out of memory", NULL);
        int i = 0;
        for (const struct elf_dynamic *d = l->dynamic; d->tag != DT_NULL; d++) {
            if (d->tag != DT_NEEDED) continue;
            l->needs[i] = load_one(l->strings + d->value, l);      /* at the end of the list: we come there */
            if (l->needs[i++] == NULL) return failed(NULL, " (needed by ", l->name);
        }
    }
    return true;
}

struct library *load_library(const char *name) {
    struct library *l = load_one(name, NULL);
    return l && load_needed(l) ? l : NULL;
}

void unload_from(struct library *first) {
    struct library **link = &libraries;
    while (*link && *link != first) link = &(*link)->next;
    *link = NULL;
    for (struct library *l = first; l; l = l->next) __syscall2(SYS_MUNMAP, l->start, l->end - l->start);
}
