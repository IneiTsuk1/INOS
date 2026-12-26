#include "ksyms.h"
#include "elf.h"
#include "heap.h"
#include "module.h"
#include "string.h"

/* A C function, or an assembly label in the code: nasm gives those no
   type ("global name:function" would). */
static bool is_code(const struct elf_symbol *e, const struct elf_section_header *sections, int shnum) {
    uint8_t type = e->info & 0xF;
    if (e->value == 0 || e->shndx == 0 || e->shndx >= shnum) return false;
    if (!(sections[e->shndx].flags & SHF_EXECINSTR)) return false;
    return type == STT_FUNC || type == STT_NOTYPE;
}

struct ksym {
    uint64_t start, size;
    const char *name;           /* points into the kernel file, which stays in memory */
};

static struct ksym *syms;
static int count;
static const char *names, *names_end;   /* the file's string table */

/* The lowest address a loaded segment was linked at: the kernel's base
   before Limine moved it. 0 if the file has no loaded segment. */
static uint64_t linked_base(const uint8_t *file, uint64_t size, const struct elf_header *h) {
    if (h->phentsize != sizeof(struct elf_program_header) ||
        h->phoff + (uint64_t)h->phnum * sizeof(struct elf_program_header) > size) return 0;
    const struct elf_program_header *ph = (const void *)(file + h->phoff);
    uint64_t lowest = UINT64_MAX;
    for (int i = 0; i < h->phnum; i++) {
        if (ph[i].type == 1 && ph[i].vaddr < lowest) lowest = ph[i].vaddr;    /* PT_LOAD */
    }
    return lowest == UINT64_MAX ? 0 : lowest;
}

int ksyms_init(const void *elf_file, uint64_t size, uint64_t virtual_base) {
    const uint8_t *file = elf_file;
    const struct elf_header *h = elf_file;
    if (file == NULL || size < sizeof(*h) || memcmp(h->ident, "\x7f" "ELF", 4) != 0 ||
        h->shentsize != sizeof(struct elf_section_header) ||
        h->shoff + (uint64_t)h->shnum * sizeof(struct elf_section_header) > size) {
        return 0;
    }
    uint64_t base = linked_base(file, size, h);
    if (base == 0) return 0;
    uint64_t slide = virtual_base - base;           /* 0 without KASLR (wraps if below: fine) */
    const struct elf_section_header *sections = (const void *)(file + h->shoff);
    for (int i = 0; i < h->shnum; i++) {
        const struct elf_section_header *s = &sections[i];
        if (s->type != SHT_SYMTAB || s->link >= h->shnum) continue;
        const struct elf_section_header *strings = &sections[s->link];
        if (s->offset + s->size > size || strings->offset + strings->size > size) return 0;
        const struct elf_symbol *table = (const void *)(file + s->offset);
        uint64_t n = s->size / sizeof(struct elf_symbol);

        int functions = 0;
        for (uint64_t j = 0; j < n; j++) {
            if (is_code(&table[j], sections, h->shnum)) functions++;
        }
        syms = kmalloc((size_t)functions * sizeof(*syms));
        if (syms == NULL) return 0;
        names = (const char *)(file + strings->offset);
        names_end = names + strings->size;
        for (uint64_t j = 0; j < n; j++) {
            const struct elf_symbol *e = &table[j];
            if (!is_code(e, sections, h->shnum) || e->name >= strings->size) continue;
            /* Insertion sort: a few hundred names, once, at boot. */
            uint64_t start = e->value + slide;
            int k = count++;
            while (k > 0 && syms[k - 1].start > start) {
                syms[k] = syms[k - 1];
                k--;
            }
            syms[k] = (struct ksym){ start, e->size, names + e->name };
        }
        return count;
    }
    return 0;
}

const char *ksyms_lookup(uint64_t address, uint64_t *start, uint64_t *offset) {
    /* Binary search for the last function that starts at or below it. */
    int low = 0, high = count - 1, found = -1;
    while (low <= high) {
        int mid = (low + high) / 2;
        if (syms[mid].start <= address) {
            found = mid;
            low = mid + 1;
        } else {
            high = mid - 1;
        }
    }
    if (found < 0) return NULL;
    const struct ksym *s = &syms[found];
    /* Assembly routines have no size: accept anything up to the next one. */
    uint64_t end = s->size ? s->start + s->size
                           : (found + 1 < count ? syms[found + 1].start : s->start + 4096);
    if (address >= end) return NULL;
    /* Overwritten, by the bug a panic is about? Then it has no name. */
    if (s->name < names || s->name >= names_end) return NULL;
    if (start) *start = s->start;
    if (offset) *offset = address - s->start;
    return s->name;
}

/* ---- Modules --------------------------------------------------------------- */

extern char text_start[], text_end[];   /* linker.ld */

#define MODULES_MAX 32

static struct module_code {
    uint64_t start, end;                /* start is 0: free; set last, and cleared first */
    char name[MODULE_NAME_MAX];
} modules[MODULES_MAX];

/* module.c calls these two with its mutex held. */
void ksyms_add_module(const char *name, uint64_t start, uint64_t size) {
    for (int i = 0; i < MODULES_MAX; i++) {
        struct module_code *m = &modules[i];
        if (m->start) continue;
        size_t length = strlen(name);
        if (length >= sizeof(m->name)) length = sizeof(m->name) - 1;
        memcpy(m->name, name, length);
        m->name[length] = '\0';
        m->end = start + size;
        __atomic_store_n(&m->start, start, __ATOMIC_RELEASE);
        return;
    }
}

void ksyms_remove_module(uint64_t start) {
    for (int i = 0; i < MODULES_MAX; i++) {
        if (modules[i].start == start) __atomic_store_n(&modules[i].start, 0, __ATOMIC_RELEASE);
    }
}

const char *ksyms_module(uint64_t address, uint64_t *offset) {
    for (int i = 0; i < MODULES_MAX; i++) {
        uint64_t start = __atomic_load_n(&modules[i].start, __ATOMIC_ACQUIRE);
        if (start == 0 || address < start || address >= modules[i].end) continue;
        if (offset) *offset = address - start;
        return modules[i].name;
    }
    return NULL;
}

bool ksyms_is_code(uint64_t address) {
    return (address >= (uint64_t)text_start && address < (uint64_t)text_end) || ksyms_module(address, NULL);
}
