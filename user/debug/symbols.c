/* What is in a program's file: .symtab names its functions and variables, and
   .debug_line, made by -gline-tables-only, says which line each piece of its code
   is from (DWARF, version 4: "6.2 Line Number Information"). */
#include "debug.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct module modules[MODULES_MAX];
int module_count;

struct elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf_section {
    uint32_t name, type;
    uint64_t flags, address, offset, size;
    uint32_t link, info;
    uint64_t alignment, entry_size;
};
struct elf_symbol {
    uint32_t name;
    uint8_t info, other;
    uint16_t section;
    uint64_t value, size;
};
#define SHT_SYMTAB 2
#define SHT_NOBITS 8
#define SHT_DYNSYM 11
#define STT_NOTYPE 0
#define STT_OBJECT 1
#define STT_FUNC   2

/* ---- Reading with care: the file may be anything ----------------------------- */

struct reader {
    const uint8_t *at, *end;
    bool bad;                       /* it ended too early: only zeros from here on */
};

static uint64_t fixed(struct reader *r, int bytes) {
    if (r->end - r->at < bytes) {
        r->bad = true;
        r->at = r->end;
        return 0;
    }
    uint64_t v = 0;
    memcpy(&v, r->at, (size_t)bytes);
    r->at += bytes;
    return v;
}

static uint64_t uleb(struct reader *r) {
    uint64_t v = 0;
    for (int shift = 0; ; shift += 7) {
        uint8_t b = (uint8_t)fixed(r, 1);
        if (shift < 64) v |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) return v;
    }
}

static int64_t sleb(struct reader *r) {
    uint64_t v = 0;
    int shift = 0;
    uint8_t b;
    do {
        b = (uint8_t)fixed(r, 1);
        if (shift < 64) v |= (uint64_t)(b & 0x7F) << shift;
        shift += 7;
    } while (b & 0x80);
    if (shift < 64 && (b & 0x40)) v |= ~0ull << shift;
    return (int64_t)v;
}

static const char *text(struct reader *r) {
    const char *s = (const char *)r->at;
    size_t n = strnlen(s, (size_t)(r->end - r->at));
    if (n == (size_t)(r->end - r->at)) {
        r->bad = true;
        r->at = r->end;
        return "";
    }
    r->at += n + 1;
    return s;
}

/* `list` with room for one more, or NULL without memory (`list` is freed). */
static void *grown(void *list, int count, size_t each) {
    if (count & (count - 1)) return list;       /* it doubles at each power of two */
    void *more = realloc(list, (size_t)(count ? count * 2 : 1) * each);
    if (more == NULL) free(list);
    return more;
}

/* ---- Lines ------------------------------------------------------------------- */

static bool add_line(struct module *m, const struct line *l) {
    m->lines = grown(m->lines, m->line_count, sizeof(*m->lines));
    if (m->lines == NULL) {
        m->line_count = 0;
        return false;
    }
    m->lines[m->line_count++] = *l;
    return true;
}

static bool add_file(struct module *m, const char *directory, const char *name) {
    m->files = grown(m->files, m->file_count, sizeof(*m->files));
    if (m->files == NULL) {
        m->file_count = 0;
        return false;
    }
    char *path = NULL;
    if (*directory && *name != '/') asprintf(&path, "%s/%s", directory, name);
    else path = strdup(name);
    if (path == NULL) return false;
    m->files[m->file_count++] = path;
    return true;
}

#define DIRECTORIES_MAX 64

/* One source file's program for the "line number machine". */
static void read_line_program(struct module *m, struct reader *r) {
    uint64_t length = fixed(r, 4);
    if (length > (uint64_t)(r->end - r->at)) {
        r->at = r->end;                         /* or the 64-bit format, which nobody makes */
        return;
    }
    struct reader u = { r->at, r->at + length, false };
    r->at += length;
    int version = (int)fixed(&u, 2);
    if (version < 2 || version > 4) return;
    uint64_t header = fixed(&u, 4);
    if (header > (uint64_t)(u.end - u.at)) return;
    const uint8_t *program = u.at + header;
    unsigned instruction = (unsigned)fixed(&u, 1);
    if (version >= 4) fixed(&u, 1);             /* operations per instruction: 1 */
    bool default_begins = fixed(&u, 1);
    int line_base = (int8_t)fixed(&u, 1);
    int line_range = (int)fixed(&u, 1);
    int opcode_base = (int)fixed(&u, 1);
    uint8_t operands[256] = { 0 };
    for (int i = 1; i < opcode_base; i++) operands[i] = (uint8_t)fixed(&u, 1);
    if (line_range == 0 || opcode_base < 10) return;

    const char *directories[DIRECTORIES_MAX] = { "" };
    int directory_count = 1;
    for (const char *d; *(d = text(&u)); ) {
        if (directory_count < DIRECTORIES_MAX) directories[directory_count++] = d;
    }
    int first_file = m->file_count - 1;         /* the program counts from 1 */
    for (const char *name; *(name = text(&u)); ) {
        uint64_t d = uleb(&u);
        uleb(&u);                               /* its time and size: not used */
        uleb(&u);
        if (!add_file(m, d < (uint64_t)directory_count ? directories[d] : "", name)) return;
    }
    if (u.bad) return;

    u.at = program;
    while (u.at < u.end && !u.bad) {
        struct line l = { .number = 1, .begins = default_begins };
        uint64_t file = 1;
        int64_t number = 1;
        bool dead = false;                      /* code that the linker left out */
        while (u.at < u.end && !l.end) {
            int op = (int)fixed(&u, 1);
            bool row = false;
            if (op >= opcode_base) {
                op -= opcode_base;
                l.address += (uint64_t)(op / line_range) * instruction;
                number += line_base + op % line_range;
                row = true;
            } else switch (op) {
            case 0: {                           /* an extended one, which says how long it is */
                uint64_t n = uleb(&u);
                if (n == 0 || n > (uint64_t)(u.end - u.at)) return;
                const uint8_t *next = u.at + n;
                int kind = (int)fixed(&u, 1);
                if (kind == 1) l.end = row = true;
                else if (kind == 2 && n == 9) {
                    l.address = fixed(&u, 8);
                    dead = l.address == UINT64_MAX;     /* see the Makefile */
                }
                u.at = next;
                break;
            }
            case 1: row = true; break;                                          /* copy */
            case 2: l.address += uleb(&u) * instruction; break;                 /* advance_pc */
            case 3: number += sleb(&u); break;                                  /* advance_line */
            case 4: file = uleb(&u); break;                                     /* set_file */
            case 6: l.begins = !l.begins; break;                                /* negate_stmt */
            case 8: l.address += (uint64_t)((255 - opcode_base) / line_range) * instruction; break;
            case 9: l.address += fixed(&u, 2); break;                           /* fixed_advance_pc */
            case 10: l.body = true; break;                                      /* set_prologue_end */
            default:                            /* columns and blocks, or a newer one */
                for (int i = 0; i < operands[op]; i++) uleb(&u);
            }
            if (!row) continue;
            l.file = file < (uint64_t)(m->file_count - first_file) ? (uint32_t)(first_file + (int)file) : 0;
            l.number = number > 0 ? (uint32_t)number : 0;
            if (!dead && !add_line(m, &l)) return;
            l.body = false;
        }
    }
}

static int by_line_address(const void *a, const void *b) {
    const struct line *x = a, *y = b;
    if (x->address != y->address) return x->address < y->address ? -1 : 1;
    if (x->end != y->end) return x->end ? -1 : 1;       /* one ends where the next begins */
    return 0;
}

/* ---- Symbols ------------------------------------------------------------------- */

static int by_symbol_address(const void *a, const void *b) {
    const struct symbol *x = a, *y = b;
    if (x->address != y->address) return x->address < y->address ? -1 : 1;
    return (int)x->global - (int)y->global;     /* the last one of an address is shown */
}

static bool within(const struct module *m, uint64_t offset, uint64_t size) {
    return offset <= m->size && size <= m->size - offset;
}

static void read_symbols(struct module *m, const struct elf_section *table, const struct elf_section *names) {
    if (table->entry_size != sizeof(struct elf_symbol) || !within(m, table->offset, table->size) ||
        !within(m, names->offset, names->size) || names->size == 0) {
        return;
    }
    const struct elf_symbol *s = (const void *)((const char *)m->data + table->offset);
    const char *strings = (const char *)m->data + names->offset;
    if (strings[names->size - 1] != '\0') return;
    size_t n = table->size / sizeof(*s);
    m->symbols = malloc((n ? n : 1) * sizeof(*m->symbols));
    if (m->symbols == NULL) return;
    for (size_t i = 0; i < n; i++) {
        int type = s[i].info & 15;
        if (s[i].section == 0 || s[i].name >= names->size || type > STT_FUNC || strings[s[i].name] == '\0') continue;
        if (strcmp(strings + s[i].name, "__image_start") == 0) continue;        /* the linker script's */
        m->symbols[m->symbol_count++] = (struct symbol){
            .address = s[i].value, .size = s[i].size, .name = strings + s[i].name,
            .function = type == STT_FUNC || type == STT_NOTYPE, .global = s[i].info >> 4 != 0,
        };
    }
    qsort(m->symbols, (size_t)m->symbol_count, sizeof(*m->symbols), by_symbol_address);
}

bool symbols_load(struct module *m, const char *path) {
    memset(m, 0, sizeof(*m));
    snprintf(m->path, sizeof(m->path), "%s", path);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0 || (size_t)st.st_size < sizeof(struct elf_header)) {
        printf("%s: cannot read its symbols\n", path);
        if (fd >= 0) close(fd);
        return false;
    }
    m->size = (size_t)st.st_size;
    m->data = mmap(NULL, m->size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m->data == MAP_FAILED) {
        m->data = NULL;
        printf("%s: no memory for its symbols\n", path);
        return false;
    }
    const struct elf_header *h = m->data;
    const char *data = m->data;
    if (memcmp(h->ident, "\x7F" "ELF", 4) != 0 || h->shentsize != sizeof(struct elf_section) || h->shoff % 8 ||
        !within(m, h->shoff, (uint64_t)h->shnum * sizeof(struct elf_section)) || h->shstrndx >= h->shnum) {
        printf("%s: no sections in it, so no symbols\n", path);
        return true;
    }
    const struct elf_section *s = (const void *)(data + h->shoff), *names = &s[h->shstrndx];
    const struct elf_section *symbols = NULL;
    for (int i = 0; i < h->shnum; i++) {
        if (s[i].type == SHT_SYMTAB || (s[i].type == SHT_DYNSYM && symbols == NULL)) symbols = &s[i];
        if (s[i].type == SHT_NOBITS || !within(m, s[i].offset, s[i].size) || s[i].name >= names->size ||
            !within(m, names->offset, names->size)) {
            continue;
        }
        const char *name = data + names->offset + s[i].name;
        if (strncmp(name, ".debug_line", names->size - s[i].name) != 0) continue;
        struct reader r = { (const uint8_t *)data + s[i].offset, (const uint8_t *)data + s[i].offset + s[i].size, false };
        while (r.end - r.at > 4) read_line_program(m, &r);
        qsort(m->lines, (size_t)m->line_count, sizeof(*m->lines), by_line_address);
    }
    if (symbols && symbols->link < h->shnum && symbols->offset % 8 == 0) read_symbols(m, symbols, &s[symbols->link]);
    return true;
}

void modules_forget(void) {
    for (int i = 0; i < module_count; i++) {
        struct module *m = &modules[i];
        if (m->data) munmap(m->data, m->size);
        for (int f = 0; f < m->file_count; f++) free(m->files[f]);
        free(m->files);
        free(m->lines);
        free(m->symbols);
    }
    module_count = 0;
}

/* ---- Questions ------------------------------------------------------------------ */

struct module *module_at(uint64_t address) {
    for (int i = 0; i < module_count; i++) {
        if (address >= modules[i].base && address < modules[i].end) return &modules[i];
    }
    return NULL;
}

const struct symbol *symbol_at(uint64_t address, struct module **in) {
    struct module *m = module_at(address);
    if (m == NULL) return NULL;
    if (in) *in = m;
    address -= m->base;
    int low = 0, high = m->symbol_count;        /* the first one after it is at `low` */
    while (low < high) {
        int middle = (low + high) / 2;
        if (m->symbols[middle].address <= address) low = middle + 1;
        else high = middle;
    }
    for (int i = low - 1; i >= 0 && i >= low - 8; i--) {
        const struct symbol *s = &m->symbols[i];
        if (address < s->address + s->size || (s->size == 0 && s->function)) return s;
    }
    return NULL;
}

const struct symbol *symbol_named(const char *name, struct module **in, int *more) {
    const struct symbol *found = NULL;
    *more = 0;
    for (int i = 0; i < module_count; i++) {
        for (int k = 0; k < modules[i].symbol_count; k++) {
            const struct symbol *s = &modules[i].symbols[k];
            if (strcmp(s->name, name) != 0) continue;
            if (found && (found->global || !s->global)) {
                (*more)++;
                continue;
            }
            if (found) (*more)++;
            found = s;
            *in = &modules[i];
        }
    }
    return found;
}

const struct line *line_at(uint64_t address, struct module **in) {
    struct module *m = module_at(address);
    if (m == NULL || m->line_count == 0) return NULL;
    *in = m;
    address -= m->base;
    int low = 0, high = m->line_count;
    while (low < high) {
        int middle = (low + high) / 2;
        if (m->lines[middle].address <= address) low = middle + 1;
        else high = middle;
    }
    if (low == 0 || m->lines[low - 1].end) return NULL;
    /* Several for one address: the one where a line begins counts. */
    int best = low - 1;
    for (int i = low - 1; i >= 0 && m->lines[i].address == m->lines[low - 1].address && !m->lines[i].end; i--) {
        if (m->lines[i].begins && (!m->lines[best].begins || m->lines[best].number == 0)) best = i;
    }
    /* Code of no line, such as a jump that several share: say the one before. */
    while (m->lines[best].number == 0 && best > 0 && !m->lines[best - 1].end) best--;
    return m->lines[best].number ? &m->lines[best] : NULL;
}

const char *line_file(const struct module *m, const struct line *l) {
    return l->file < (uint32_t)m->file_count ? m->files[l->file] : "?";
}

static bool file_is(const char *path, const char *name) {
    size_t a = strlen(path), b = strlen(name);
    return a >= b && strcmp(path + a - b, name) == 0 && (a == b || path[a - b - 1] == '/');
}

uint64_t line_address(const char *file, uint32_t number) {
    uint64_t found = 0;
    uint32_t nearest = UINT32_MAX;
    for (int i = 0; i < module_count; i++) {
        const struct module *m = &modules[i];
        for (int k = 0; k < m->line_count; k++) {
            const struct line *l = &m->lines[k];
            if (!l->begins || l->end || l->number < number || l->number >= nearest || !file_is(line_file(m, l), file)) continue;
            nearest = l->number;
            found = m->base + l->address;
        }
    }
    return found;
}

uint64_t function_body(uint64_t address) {
    struct module *m;
    const struct symbol *s = symbol_at(address, &m);
    if (s == NULL) return address;
    for (int i = 0; i < m->line_count; i++) {
        const struct line *l = &m->lines[i];
        if (l->body && l->address >= s->address && l->address < s->address + s->size) return m->base + l->address;
    }
    return address;
}

const char *describe(uint64_t address) {
    static char out[320];
    struct module *m = NULL, *with_line = NULL;
    const struct symbol *s = symbol_at(address, &m);
    const struct line *l = line_at(address, &with_line);
    int n;
    if (s == NULL) n = snprintf(out, sizeof(out), "0x%lx", address);
    else if (address - m->base == s->address) n = snprintf(out, sizeof(out), "%.120s", s->name);
    else n = snprintf(out, sizeof(out), "%.120s+%lu", s->name, address - m->base - s->address);
    if (l) snprintf(out + n, sizeof(out) - (size_t)n, " (%.140s:%u)", line_file(with_line, l), l->number);
    else if (s && m != &modules[0]) snprintf(out + n, sizeof(out) - (size_t)n, " in %.100s", m->path);
    return out;
}
