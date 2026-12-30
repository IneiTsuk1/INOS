/* Symbols and relocations: libraries get to know each other's addresses. */
#include "ld.h"
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>

/* DT_GNU_HASH: four numbers, a filter that knows most names that are not there,
   then for each bucket its first symbol, then each symbol's hash, whose lowest
   bit says that the bucket ends. */
const struct elf_symbol *symbol_in(const struct library *l, const char *name) {
    if (l->hash == NULL) return NULL;
    uint32_t hash = 5381;
    for (const char *c = name; *c; c++) hash = hash * 33 + (uint8_t)*c;
    uint32_t buckets = l->hash[0], first = l->hash[1], words = l->hash[2], shift = l->hash[3];
    if (buckets == 0 || words == 0) return NULL;
    const uint64_t *filter = (const uint64_t *)(l->hash + 4);
    const uint32_t *bucket = (const uint32_t *)(filter + words), *hashes = bucket + buckets;
    uint64_t word = filter[hash / 64 % words];
    if (!(word >> (hash % 64) & word >> ((hash >> shift) % 64) & 1)) return NULL;
    for (uint32_t i = bucket[hash % buckets]; i >= first; i++) {
        uint32_t other = hashes[i - first];
        const struct elf_symbol *s = &l->symbols[i];
        if ((other | 1) == (hash | 1) && s->section != 0 && (s->info & 15) != STT_TLS &&
            strcmp(l->strings + s->name, name) == 0) {
            return s;
        }
        if (other & 1) break;
    }
    return NULL;
}

struct library *walk_family(struct library *l) {
    static unsigned walk;
    walk++;
    l->seen = walk;
    l->walk_next = NULL;
    struct library *last = l;
    for (struct library *at = l; at; at = at->walk_next) {
        for (int i = 0; i < at->need_count; i++) {
            struct library *n = at->needs[i];
            if (n->seen == walk) continue;
            n->seen = walk;
            n->walk_next = NULL;
            last = last->walk_next = n;
        }
    }
    return l;
}

bool find_symbol(const char *name, struct library *root, uint64_t *address) {
    for (struct library *l = libraries; l; l = l->next) {
        const struct elf_symbol *s = l->global ? symbol_in(l, name) : NULL;
        if (s) return *address = l->base + s->value, true;
    }
    for (struct library *l = root ? walk_family(root) : NULL; l; l = l->walk_next) {
        const struct elf_symbol *s = symbol_in(l, name);
        if (s) return *address = l->base + s->value, true;
    }
    return false;
}

static bool relocate(struct library *l, const struct elf_rela *r, size_t count, struct library *root) {
    for (size_t i = 0; i < count; i++) {
        uint32_t type = (uint32_t)r[i].info;
        uint64_t value = 0;
        if (type == R_X86_64_NONE) continue;
        if (type == R_X86_64_RELATIVE) {
            value = l->base;
        } else if (type == R_X86_64_64 || type == R_X86_64_GLOB_DAT || type == R_X86_64_JUMP_SLOT) {
            const struct elf_symbol *s = &l->symbols[r[i].info >> 32];
            const char *name = l->strings + s->name;
            if (s->info >> 4 == STB_LOCAL) {
                value = l->base + s->value;
            } else if (!find_symbol(name, root, &value) && s->info >> 4 != STB_WEAK) {
                return failed(l->name, ": nobody has the symbol ", name);
            }
        } else {
            return failed(l->name, ": it has a kind of relocation that inos does not know", NULL);
        }
        if (type != R_X86_64_GLOB_DAT && type != R_X86_64_JUMP_SLOT) value += (uint64_t)r[i].addend;
        /* It need not be aligned. */
        memcpy((void *)(l->base + r[i].offset), &value, sizeof(value));
    }
    return true;
}

bool link_from(struct library *first, struct library *root) {
    for (struct library *l = first; l; l = l->next) {
        if (!relocate(l, l->relocations, l->relocation_count, root) ||
            !relocate(l, l->calls, l->call_count, root)) return false;
        if (l->relro_end > l->relro_start &&
            __syscall3(SYS_MPROTECT, (long)l->relro_start, (long)(l->relro_end - l->relro_start), PROT_READ) < 0) {
            return failed(l->name, ": cannot be protected", NULL);
        }
    }
    return true;
}

/* ---- Constructors and destructors ----------------------------------------------------- */

static int program_argc;
static char **program_argv, **program_envp;
static struct library *to_finish;

void set_program_arguments(int argc, char **argv, char **envp) {
    program_argc = argc;
    program_argv = argv;
    program_envp = envp;
}

void construct(struct library *l) {
    if (l->ready) return;                       /* also when two need each other */
    l->ready = true;
    for (int i = 0; i < l->need_count; i++) construct(l->needs[i]);
    l->finish_next = to_finish;
    to_finish = l;
    if (l->init) l->init(program_argc, program_argv, program_envp);
    for (size_t i = 0; i < l->init_count; i++) l->inits[i](program_argc, program_argv, program_envp);
}

void destruct_all(void) {
    while (to_finish) {
        struct library *l = to_finish;
        to_finish = l->finish_next;
        for (size_t i = l->fini_count; i > 0; i--) l->finis[i - 1]();
        if (l->fini) l->fini();
    }
}
