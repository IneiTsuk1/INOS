/* /lib/ld-inos.so, the dynamic linker (docs/shared-libraries.md). The kernel puts
   it next to a program that names it, and starts it first.

   It runs before the C library is ready, and libraries call it later. So it
   uses system calls and the string functions that need nothing else: no errno,
   no malloc, no stdio. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <elf.h>
#include <sys/stat.h>

/* The functions that programs see: all others are hidden (-fvisibility=hidden). */
#define EXPORTED __attribute__((visibility("default")))

typedef void (*start_function)(int, char **, char **);
typedef void (*end_function)(void);

/* The program, a library, or the dynamic linker itself. */
struct library {
    const char *name;                   /* what others call it (DT_SONAME), or its file's name */
    const char *path;                   /* where it was found; NULL for the program */
    struct stat file;                   /* the same file is never loaded twice */
    uint64_t base;                      /* what to add to the addresses in the file */
    uint64_t start, end;                /* its memory */

    const struct elf_dynamic *dynamic;
    const char *strings;
    const struct elf_symbol *symbols;
    const uint32_t *hash;               /* DT_GNU_HASH */
    const struct elf_rela *relocations, *calls;
    size_t relocation_count, call_count;
    start_function init;
    const start_function *inits;
    end_function fini;
    const end_function *finis;
    size_t init_count, fini_count;
    uint64_t relro_start, relro_end;    /* only read once it is linked */

    const char *run_path;               /* DT_RUNPATH: folders where its own needs may be, or NULL */
    struct library **needs;
    int need_count;
    bool global;                        /* everybody may use its symbols */
    bool ready;                         /* its constructors have run, or do now */
    unsigned opened;                    /* dlopen without dlclose */

    struct library *next;               /* in the order in which they were loaded */
    struct library *finish_next;        /* destructors run in the opposite order of constructors */
    unsigned seen;                      /* walk_family: the last walk that came here */
    struct library *walk_next;
};

extern struct library *libraries;       /* the program is the first */
extern const char *library_path;        /* LD_LIBRARY_PATH, or NULL */
extern bool secure;                     /* the program has other rights than who started it */

/* ---- main.c ------------------------------------------------------------------------ */

/* Remember what went wrong, for dlerror: the texts one after another. Returns false. */
bool failed(const char *a, const char *b, const char *c);

/* Memory that stays, zeroed. NULL if there is none. */
void *allocate(size_t size);

/* ---- load.c ------------------------------------------------------------------------ */

/* Understand the dynamic table of l, which is in memory at l->base. */
bool read_dynamic(struct library *l);

/* The library `name` that is there already, or NULL. */
struct library *find_loaded(const char *name);

/* It and all that it needs, in memory but not linked yet. NULL if it fails. */
struct library *load_library(const char *name);

/* The same for what l and those after it in the list need. */
bool load_needed(struct library *l);

/* Take away `first` and all after it: they were not linked yet, or not well. */
void unload_from(struct library *first);

/* ---- link.c ------------------------------------------------------------------------ */

/* The symbol in l itself, or NULL. */
const struct elf_symbol *symbol_in(const struct library *l, const char *name);

/* l first, then what it needs, then what those need: a list through walk_next. */
struct library *walk_family(struct library *l);

/* Where `name` is, among the global libraries, then in the family of `root`
   (or NULL). False if it is nowhere. */
bool find_symbol(const char *name, struct library *root, uint64_t *address);

/* Relocate `first` and all after it. root: whom dlopen asked for, or NULL. */
bool link_from(struct library *first, struct library *root);

/* Run the constructors of l, after those of what it needs. */
void construct(struct library *l);
void destruct_all(void);
void set_program_arguments(int argc, char **argv, char **envp);
