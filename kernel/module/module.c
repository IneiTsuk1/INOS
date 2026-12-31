#include "module.h"
#include "elf.h"
#include "heap.h"
#include "ksyms.h"
#include "mapping.h"
#include "memory.h"
#include "modsig.h"
#include "mutex.h"
#include "perm.h"
#include "pmm.h"
#include "log.h"
#include "print.h"
#include "random.h"
#include "string.h"
#include "tlb.h"
#include "vfs.h"
#include "vmm.h"
#include "inos/errno.h"

/* Where modules go. Code calls and reaches data with 32-bit distances, so a
   module has to be within 2 GiB of all of the kernel. The kernel is somewhere
   in the top 2 GiB (KASLR) and smaller than 1 GiB, so in the half of that where it does not
   begin there is room, except for what may stick out of the first half. A
   random part of that half is the modules' area. */
#define HALF        (1ull << 30)
#define AREA_SIZE   (64ull << 20)
#define AREA_MARGIN (64ull << 20)       /* free on both sides: more than the kernel's size */
#define MAX_FILE    (1ull << 20)
#define MAX_PAGES   1024                /* 4 MiB: with its .bss */
#define DIRECTORY   "/lib/modules/"
#define INFO_SECTION ".module_info"     /* module.h */

/* The three parts of a module, each with its own rights: never both
   writable and executable. */
enum part { TEXT, RODATA, DATA, PARTS };
static const uint64_t part_flags[PARTS] = {
    [TEXT] = 0, [RODATA] = PTE_NO_EXECUTE, [DATA] = PTE_WRITABLE | PTE_NO_EXECUTE,
};

struct module {
    struct module *next;
    uint64_t base;                      /* where its pages are: TEXT, RODATA, DATA */
    uint64_t pages[PARTS];
    const struct module_info *info;     /* in its RODATA */
};

/* A module's file while it is loaded. */
struct image {
    const uint8_t *file;                /* aligned as kmalloc does, so its structs are too */
    uint64_t size;
    const struct elf_section_header *sections;
    unsigned count;
    const struct elf_symbol *symbols;
    uint64_t symbol_count;
    const char *names;                  /* the symbols' */
    uint64_t names_size;
    uint64_t *where;                    /* the address of each section, 0: not in memory */
};

static struct mutex modules_lock;       /* the list, and loading and unloading */
MUTEX_STATS(modules, &modules_lock, "modules");
static struct module *modules;

static uint64_t total_pages(const struct module *m) {
    return m->pages[TEXT] + m->pages[RODATA] + m->pages[DATA];
}

static uint64_t part_start(const struct module *m, enum part part) {
    uint64_t at = m->base;
    for (int p = 0; p < (int)part; p++) at += m->pages[p] * PAGE_SIZE;
    return at;
}

/* ---- Reading the file --------------------------------------------------- */

/* Are there `count` things of `each` bytes at `offset`? */
static bool in_file(const struct image *im, uint64_t offset, uint64_t count, uint64_t each) {
    return offset <= im->size && count <= (im->size - offset) / each;
}

/* Does the name of section `s` begin with `start`? */
static bool named(const struct image *im, const struct elf_section_header *s, const char *start) {
    const struct elf_header *h = (const void *)im->file;
    size_t length = strlen(start);
    if (h->shstrndx >= im->count) return false;
    const struct elf_section_header *names = &im->sections[h->shstrndx];
    return names->type != SHT_NOBITS && in_file(im, names->offset, names->size, 1) && s->name < names->size &&
           names->size - s->name >= length && memcmp(im->file + names->offset + s->name, start, length) == 0;
}

/* Constants with addresses in them are "writable" to the compiler, since
   they have to be filled in. That is done before anything runs, so they are
   as read-only as the others: above all the pointers to functions. */
static enum part part_of(const struct image *im, const struct elf_section_header *s) {
    if (s->flags & SHF_EXECINSTR) return TEXT;
    bool constant = named(im, s, ".data.rel.ro") || named(im, s, INFO_SECTION);
    return (s->flags & SHF_WRITE) && !constant ? DATA : RODATA;
}

/* Find the sections and symbols, and check everything that is used later. The
   file is signed, so a bad one is a mistake and not an attack, but a mistake
   should not take the kernel down either. NULL, or what is wrong. */
static const char *read_headers(struct image *im) {
    const struct elf_header *h = (const void *)im->file;
    if (im->size < sizeof(*h) || memcmp(h->ident, "\x7F" "ELF\x02\x01", 6) != 0 || h->type != ET_REL ||
        h->machine != 0x3E || h->shentsize != sizeof(struct elf_section_header)) {
        return "it is not an x86-64 module";
    }
    if (h->shoff % 8 != 0 || !in_file(im, h->shoff, h->shnum, sizeof(struct elf_section_header))) {
        return "its section headers are damaged";
    }
    im->sections = (const void *)(im->file + h->shoff);
    im->count = h->shnum;
    for (unsigned i = 0; i < im->count; i++) {
        const struct elf_section_header *s = &im->sections[i];
        if (s->type != SHT_NOBITS && !in_file(im, s->offset, s->size, 1)) return "a section is damaged";
        if (s->type == SHT_REL) return "it has relocations of the wrong kind";
        if (s->flags & SHF_ALLOC) {
            if ((s->flags & SHF_WRITE) && (s->flags & SHF_EXECINSTR)) return "a section is writable and executable";
            if (s->addralign > PAGE_SIZE || (s->addralign & (s->addralign - 1))) return "a section's alignment is wrong";
            if (s->size > MAX_PAGES * PAGE_SIZE) return "it is too big";
        }
        if (s->type != SHT_SYMTAB) continue;
        if (im->symbols || s->offset % 8 != 0 || s->link >= im->count) return "its symbol table is damaged";
        const struct elf_section_header *strings = &im->sections[s->link];
        if (strings->type == SHT_NOBITS || strings->size == 0 || !in_file(im, strings->offset, strings->size, 1) ||
            im->file[strings->offset + strings->size - 1] != '\0') {
            return "its symbols' names are damaged";
        }
        im->symbols = (const void *)(im->file + s->offset);
        im->symbol_count = s->size / sizeof(struct elf_symbol);
        im->names = (const char *)im->file + strings->offset;
        im->names_size = strings->size;
    }
    return im->symbols ? NULL : "it has no symbols";
}

/* The section that MODULE() made. */
static const struct elf_section_header *info_section(const struct image *im) {
    for (unsigned i = 0; i < im->count; i++) {
        const struct elf_section_header *s = &im->sections[i];
        if (named(im, s, INFO_SECTION) && s->type != SHT_NOBITS && (s->flags & SHF_ALLOC) &&
            s->size >= MODULE_ABI_SIZE) {
            return s;
        }
    }
    return NULL;
}

/* Give every section that is needed in memory its place: im->where, from 0
   on until the module's own is known, and how many pages each part takes. */
static bool lay_out(struct image *im, struct module *m) {
    uint64_t start = 0;
    for (int p = 0; p < PARTS; p++) {
        uint64_t at = start;
        for (unsigned i = 0; i < im->count; i++) {
            const struct elf_section_header *s = &im->sections[i];
            if (!(s->flags & SHF_ALLOC) || part_of(im, s) != (enum part)p) continue;
            if (s->addralign > 1) at = (at + s->addralign - 1) & ~(s->addralign - 1);
            im->where[i] = at;
            at += s->size;
            if (at > MAX_PAGES * PAGE_SIZE) return false;
        }
        at = align_up(at);
        m->pages[p] = (at - start) / PAGE_SIZE;
        start = at;
    }
    return m->pages[TEXT] > 0;
}

/* ---- Its memory --------------------------------------------------------- */

/* 0 if the mapping policy has no place for it (docs/memory.md). */
static uint64_t area_start(void) {
    static uint64_t start;
    if (start == 0) {
        uint64_t half = vmm_kernel_base() < KERNEL_LINK_BASE + HALF ? KERNEL_LINK_BASE + HALF : KERNEL_LINK_BASE;
        uint64_t choices = (HALF - 2 * AREA_MARGIN - AREA_SIZE) / PAGE_SIZE;
        uint64_t area = half + AREA_MARGIN + random_u64() % choices * PAGE_SIZE;
        if (mapping_allow_modules(area, area + AREA_SIZE)) start = area;
    }
    return start;
}

/* A free piece of the area, with an unmapped page after it. 0 if there is none. */
static uint64_t find_room(uint64_t pages) {
    uint64_t at = area_start(), end = at + AREA_SIZE;
    if (at == 0) return 0;
    for (const struct module *m = modules; m != NULL;) {
        uint64_t m_end = m->base + (total_pages(m) + 1) * PAGE_SIZE;
        if (at < m_end && m->base < at + (pages + 1) * PAGE_SIZE) {
            at = m_end;
            m = modules;                /* does the new place touch another one? */
        } else {
            m = m->next;
        }
    }
    return at + (pages + 1) * PAGE_SIZE <= end ? at : 0;
}

/* Give the first `pages` pages of a module back. */
static void unmap_pages(const struct module *m, uint64_t pages) {
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t page = m->base + i * PAGE_SIZE, frame = vmm_unmap(page);
        tlb_shootdown(page, page + PAGE_SIZE);      /* before someone else gets the frame */
        if (pmm_owner(frame) == PAGE_MODULE) vmm_protect_module_page(frame, false);
        pmm_free_page(frame);
    }
}

/* New pages of zeros, for now writable and never executable. */
static bool map_pages(const struct module *m) {
    for (uint64_t i = 0; i < total_pages(m); i++) {
        uint64_t frame = pmm_alloc_page();
        if (frame == 0 || !vmm_map(m->base + i * PAGE_SIZE, frame, PTE_WRITABLE | PTE_NO_EXECUTE)) {
            if (frame) pmm_free_page(frame);
            unmap_pages(m, i);
            return false;
        }
        memset((void *)(m->base + i * PAGE_SIZE), 0, PAGE_SIZE);
    }
    return true;
}

/* Everything is written: each part gets its own rights. Code and constants
   cannot be written through the direct map either. */
static bool protect_pages(const struct module *m) {
    for (int p = 0; p < PARTS; p++) {
        uint64_t start = part_start(m, p);
        for (uint64_t i = 0; i < m->pages[p]; i++) {
            uint64_t page = start + i * PAGE_SIZE, frame = vmm_translate(page);
            if (!vmm_map(page, frame, part_flags[p])) return false;
            if (p != DATA && !vmm_protect_module_page(frame, true)) return false;
        }
    }
    tlb_shootdown(m->base, m->base + total_pages(m) * PAGE_SIZE);
    return true;
}

/* ---- Linking ------------------------------------------------------------ */

/* The address of symbol `index`: in the module, or the kernel's (kexports.c). */
static bool symbol_address(const struct image *im, uint64_t index, uint64_t *out) {
    if (index >= im->symbol_count) return false;
    const struct elf_symbol *s = &im->symbols[index];
    if (s->shndx == SHN_UNDEF) {
        if (s->name >= im->names_size) return false;
        const char *name = im->names + s->name;
        *out = kexport_find(name);
        if (*out == 0) klog(LOG_ERROR, "module", "it needs %s, which the kernel does not offer (kernel/module/kexports.c)", name);
        return *out != 0;
    }
    if (s->shndx >= im->count || im->where[s->shndx] == 0 || s->value > im->sections[s->shndx].size) return false;
    *out = im->where[s->shndx] + s->value;
    return true;
}

static bool relocate(const struct image *im, const struct elf_section_header *table) {
    const struct elf_section_header *target = &im->sections[table->info];
    const struct elf_rela *rela = (const void *)(im->file + table->offset);
    for (uint64_t i = 0; i < table->size / sizeof(*rela); i++) {
        const struct elf_rela *r = &rela[i];
        uint32_t type = (uint32_t)r->info;
        uint64_t symbol, width = type == R_X86_64_64 ? 8 : 4;
        if (r->offset > target->size || target->size - r->offset < width) return false;
        if (!symbol_address(im, r->info >> 32, &symbol)) return false;
        uint64_t place = im->where[table->info] + r->offset;
        uint64_t value = symbol + (uint64_t)r->addend;
        if (type == R_X86_64_PC32 || type == R_X86_64_PLT32) {
            value -= place;
            if ((int64_t)value != (int32_t)value) return false;     /* too far: cannot happen in the area */
        } else if (type != R_X86_64_64) {
            klog(LOG_ERROR, "module", "relocation type %u is not supported", type);
            return false;
        }
        memcpy((void *)place, &value, width);
    }
    return true;
}

/* Copy the sections to their places, and fill in the addresses. */
static bool link_module(const struct image *im) {
    for (unsigned i = 0; i < im->count; i++) {
        const struct elf_section_header *s = &im->sections[i];
        if (im->where[i] && s->type != SHT_NOBITS) memcpy((void *)im->where[i], im->file + s->offset, s->size);
    }
    for (unsigned i = 0; i < im->count; i++) {
        const struct elf_section_header *s = &im->sections[i];
        if (s->type != SHT_RELA || s->info >= im->count || im->where[s->info] == 0) continue;    /* for debuggers */
        if (im->sections[s->info].type == SHT_NOBITS || s->offset % 8 != 0 || !relocate(im, s)) return false;
    }
    return true;
}

/* ---- Loading and unloading ---------------------------------------------- */

static struct module *find_module(const char *name) {
    struct module *m = modules;
    while (m != NULL && strcmp(m->info->name, name) != 0) m = m->next;
    return m;
}

static bool in_text(const struct module *m, uint64_t address) {
    return address >= m->base && address < m->base + m->pages[TEXT] * PAGE_SIZE;
}

/* Does what MODULE() said make sense? */
static bool info_ok(const struct module *m) {
    const struct module_info *info = m->info;
    if (info->name[0] == '\0' || info->name[MODULE_NAME_MAX - 1] != '\0' ||
        info->about[sizeof(info->about) - 1] != '\0') {
        return false;
    }
    for (const char *c = info->name; *c; c++) {
        if (*c <= ' ' || *c == '/' || *c > '~') return false;       /* /proc/modules has them in columns */
    }
    return in_text(m, (uint64_t)info->init) && (info->exit == NULL || in_text(m, (uint64_t)info->exit));
}

/* The signature is good: make a module of the image. */
static int64_t start_module(struct image *im, struct module *m, const char **problem) {
    *problem = read_headers(im);
    if (*problem) return -ENOEXEC;
    const struct elf_section_header *info = info_section(im);
    *problem = "it does not say what it is: MODULE() is missing";
    if (info == NULL) return -ENOEXEC;
    *problem = "it was built for another kernel: build and sign it again";
    if (memcmp(im->file + info->offset, MODULE_ABI, sizeof(MODULE_ABI)) != 0) return -ENOEXEC;
    *problem = "its MODULE() is wrong";
    if (info->size != sizeof(struct module_info)) return -ENOEXEC;

    *problem = "out of memory";
    im->where = kmalloc(im->count * sizeof(*im->where));
    if (im->where == NULL) return -ENOMEM;
    memset(im->where, 0, im->count * sizeof(*im->where));
    *problem = "it is too big, or has no code";
    if (!lay_out(im, m)) return -ENOEXEC;
    *problem = "out of memory";
    m->base = find_room(total_pages(m));
    if (m->base == 0) return -ENOMEM;
    for (unsigned i = 0; i < im->count; i++) {
        if (im->sections[i].flags & SHF_ALLOC) im->where[i] += m->base;
    }
    if (!map_pages(m)) return -ENOMEM;
    m->info = (const void *)im->where[info - im->sections];

    int64_t error = -ENOEXEC;
    *problem = "it could not be linked to the kernel";
    if (link_module(im)) {
        *problem = "its MODULE() is wrong";
        if (info_ok(m)) error = 0;
    }
    if (!error && find_module(m->info->name)) {
        *problem = "a module of that name is loaded";
        error = -EEXIST;
    }
    if (!error && !protect_pages(m)) {
        *problem = "out of memory";
        error = -ENOMEM;
    }
    if (!error) {
        *problem = "it did not start";
        ksyms_add_module(m->info->name, m->base, m->pages[TEXT] * PAGE_SIZE);    /* for stack traces */
        error = m->info->init();
        if (error > 0) error = -EIO;                /* not what module.h asks for */
    }
    if (error) {
        ksyms_remove_module(m->base);
        unmap_pages(m, total_pages(m));
    }
    return error;
}

int64_t module_load(const char *path) {
    struct vfs_node node;
    if (!vfs_find(path, &node)) return -ENOENT;
    if (node.is_directory) return -EISDIR;
    if (!perm_may(&node, PERM_READ)) return -EACCES;
    if (node.size > MAX_FILE) return -EFBIG;
    uint8_t *file = vfs_read_file(&node);
    if (file == NULL) return -EIO;
    struct module *m = kmalloc(sizeof(*m));
    if (m == NULL) {
        kfree(file);
        return -ENOMEM;
    }
    memset(m, 0, sizeof(*m));

    /* From here on only this copy counts: the file may change meanwhile. */
    struct image im = { .file = file };
    int64_t error = -EKEYREJECTED;
    const char *problem = modsig_problem(file, node.size, &im.size);
    mutex_lock(&modules_lock);
    if (problem == NULL) error = start_module(&im, m, &problem);
    if (error == 0) {
        m->next = modules;
        modules = m;
        klog(LOG_INFO, "module", "%s loaded at %p, its signature is good", m->info->name, (void *)m->base);
    } else {
        klog(LOG_ERROR, "module", "%s refused: %s (error %d)", path, problem, (int)-error);
    }
    mutex_unlock(&modules_lock);
    kfree(im.where);
    kfree(file);
    if (error) kfree(m);
    return error;
}

int64_t module_unload(const char *name) {
    int64_t error = 0;
    mutex_lock(&modules_lock);
    struct module *m = find_module(name);
    if (m == NULL) error = -ENOENT;
    else if (m->info->exit == NULL) error = -EBUSY;
    if (!error) {
        m->info->exit();
        struct module **link = &modules;
        while (*link != m) link = &(*link)->next;
        *link = m->next;
        klog(LOG_INFO, "module", "%s unloaded", m->info->name);
        ksyms_remove_module(m->base);
        unmap_pages(m, total_pages(m));
        kfree(m);
    }
    mutex_unlock(&modules_lock);
    return error;
}

void module_list(void) {
    mutex_lock(&modules_lock);
    for (const struct module *m = modules; m != NULL; m = m->next) {
        kprintf("%s %lu %s\n", m->info->name, total_pages(m) * PAGE_SIZE, m->info->about);
    }
    mutex_unlock(&modules_lock);
}

void module_load_boot(void) {
    struct vfs_node node;
    if (!vfs_find("/etc/modules", &node) || node.is_directory) return;
    char *text = (char *)vfs_read_file(&node);
    if (text == NULL) return;
    for (char *line = text; *line;) {
        char *end = line;
        while (*end && *end != '\n') end++;
        char *next = *end ? end + 1 : end;
        while (end > line && (end[-1] == ' ' || end[-1] == '\r')) end--;
        *end = '\0';
        size_t length = strlen(line);
        if (length > 0 && line[0] != '#') {
            char path[sizeof(DIRECTORY) + MODULE_NAME_MAX + 3] = DIRECTORY;
            if (length < MODULE_NAME_MAX) {
                memcpy(path + sizeof(DIRECTORY) - 1, line, length);
                memcpy(path + sizeof(DIRECTORY) - 1 + length, ".ko", 4);
                if (module_load(path) == -ENOENT) klog(LOG_WARNING, "module", "there is no %s", path);
            } else {
                klog(LOG_WARNING, "module", "a name in /etc/modules is too long");
            }
        }
        line = next;
    }
    kfree(text);
}
