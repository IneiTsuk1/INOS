/* Where a program with shared libraries begins, and dlopen and its friends. */
#include "ld.h"
#include <dlfcn.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include "inos/abi.h"

#define PAGE 4096ull

/* ---- What went wrong --------------------------------------------------------------- */

static char error[256];
static bool error_is_new;

static void append(const char *text) {
    size_t at = strlen(error);
    while (text && *text && at < sizeof(error) - 1) error[at++] = *text++;
    error[at] = '\0';
}

/* With NULL for `a`, more about the same error. */
bool failed(const char *a, const char *b, const char *c) {
    if (a) error[0] = '\0';
    append(a);
    append(b);
    append(c);
    if (a == NULL) append(")");
    error_is_new = true;
    return false;
}

/* ---- Memory ------------------------------------------------------------------------- */

static struct { uint8_t *at, *end; } memory;

void *allocate(size_t size) {
    size = (size + 15) & ~(size_t)15;
    if (size > (size_t)(memory.end - memory.at)) {
        size_t length = size > 4 * PAGE ? (size + PAGE - 1) & ~(PAGE - 1) : 4 * PAGE;
        long got = __syscall6(SYS_MMAP, 0, (long)length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (got < 0) return NULL;
        memory.at = (uint8_t *)got;
        memory.end = memory.at + length;
    }
    void *p = memory.at;
    memory.at += size;
    memset(p, 0, size);                         /* a dlopen that failed may have used it */
    return p;
}

/* ---- One thread at a time ----------------------------------------------------------- */

/* A constructor may call dlopen: the same thread may lock it again. */
static int lock_owner, lock_depth;              /* the owner's id, or 0 */

static void lock(void) {
    int me = (int)__syscall0(SYS_GETTID), other;
    while ((other = __sync_val_compare_and_swap(&lock_owner, 0, me)) != 0 && other != me) {
        __syscall6(SYS_FUTEX, (long)&lock_owner, FUTEX_WAIT_PRIVATE, other, 0, 0, 0);
    }
    lock_depth++;
}

static void unlock(void) {
    if (--lock_depth > 0) return;
    __atomic_store_n(&lock_owner, 0, __ATOMIC_SEQ_CST);
    __syscall6(SYS_FUTEX, (long)&lock_owner, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
}

/* ---- dlopen --------------------------------------------------------------------------- */

static bool is_handle(void *handle) {
    for (struct library *l = libraries; l; l = l->next) if (l == handle && l->opened > 0) return true;
    return failed("this is not a library that is open", NULL, NULL);
}

static struct library *open_library(const char *path, int flags) {
    struct library *last = libraries;
    while (last->next) last = last->next;
    uint8_t *mark = memory.at, *end = memory.end;
    struct library *l;
    if (flags & RTLD_NOLOAD) {
        l = find_loaded(path);
        if (l == NULL) failed(path, ": it is not loaded", NULL);
    } else {
        l = load_library(path);
        if (l == NULL || !link_from(last->next, l)) {
            unload_from(last->next);
            if (memory.end == end) memory.at = mark;
            return NULL;
        }
    }
    if (l && (flags & RTLD_GLOBAL)) {
        for (struct library *f = walk_family(l); f; f = f->walk_next) f->global = true;
    }
    if (l) construct(l);
    return l;
}

EXPORTED void *dlopen(const char *path, int flags) {
    if (!(flags & (RTLD_LAZY | RTLD_NOW))) {
        failed("dlopen needs RTLD_NOW or RTLD_LAZY", NULL, NULL);
        return NULL;
    }
    lock();
    struct library *l = path ? open_library(path, flags) : libraries;
    if (l) l->opened++;
    unlock();
    return l;
}

EXPORTED int dlclose(void *handle) {
    lock();
    bool ok = is_handle(handle);
    if (ok) ((struct library *)handle)->opened--;
    unlock();
    return ok ? 0 : -1;
}

/* The one after the library that `from` is in. */
static bool find_next(const char *name, uint64_t from, uint64_t *address) {
    struct library *l = libraries;
    while (l && !(from >= l->start && from < l->end)) l = l->next;
    for (l = l ? l->next : NULL; l; l = l->next) {
        const struct elf_symbol *s = l->global ? symbol_in(l, name) : NULL;
        if (s) return *address = l->base + s->value, true;
    }
    return false;
}

static bool find_in(struct library *root, const char *name, uint64_t *address) {
    for (struct library *l = walk_family(root); l; l = l->walk_next) {
        const struct elf_symbol *s = symbol_in(l, name);
        if (s) return *address = l->base + s->value, true;
    }
    return false;
}

EXPORTED void *dlsym(void *handle, const char *name) {
    uint64_t address = 0;
    lock();
    bool found, known = true;
    if (handle == RTLD_NEXT) found = find_next(name, (uint64_t)__builtin_return_address(0), &address);
    else if (handle == RTLD_DEFAULT || handle == libraries) found = find_symbol(name, NULL, &address);
    else found = (known = is_handle(handle)) && find_in(handle, name, &address);
    if (!found && known) failed("nobody has the symbol ", name, NULL);
    unlock();
    return found ? (void *)address : NULL;
}

EXPORTED char *dlerror(void) {
    bool was = error_is_new;
    error_is_new = false;
    return was ? error : NULL;
}

/* The C library calls these, once it can be used itself: in __libc_start and exit. */
EXPORTED void __run_constructors(void) {
    lock();
    construct(libraries);
    unlock();
}

EXPORTED void __run_destructors(void) {
    lock();
    destruct_all();
    unlock();
}

/* ---- The start ------------------------------------------------------------------------ */

extern const struct elf_header __ehdr_start __attribute__((visibility("hidden")));
extern const struct elf_dynamic _DYNAMIC[] __attribute__((visibility("hidden")));

/* Our own pointers, before anything uses one of them. We are linked with
   -Bsymbolic, so there are no symbols to look for. */
static void relocate_self(uint64_t base) {
    const struct elf_rela *r = NULL;
    uint64_t size = 0;
    for (const struct elf_dynamic *d = _DYNAMIC; d->tag != DT_NULL; d++) {
        if (d->tag == DT_RELA) r = (const struct elf_rela *)(base + d->value);
        if (d->tag == DT_RELASZ) size = d->value;
        if (d->tag == DT_JMPREL) __builtin_trap();
    }
    for (uint64_t i = 0; r && i < size / sizeof(*r); i++) {
        if ((uint32_t)r[i].info != R_X86_64_RELATIVE) __builtin_trap();
        *(uint64_t *)(base + r[i].offset) = base + (uint64_t)r[i].addend;
    }
}

static struct library program = { .name = "the program", .global = true };
static struct library ourselves = { .name = "ld-inos.so", .global = true, .ready = true };

/* The kernel has loaded the program: only find out where. */
static bool describe_program(const struct elf_program_header *p, uint64_t count) {
    if (p == NULL) return failed("its program headers are not in its memory", NULL, NULL);
    for (uint64_t i = 0; i < count; i++) if (p[i].type == PT_PHDR) program.base = (uint64_t)p - p[i].vaddr;
    program.start = UINT64_MAX;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t start = program.base + p[i].vaddr;
        if (p[i].type == PT_DYNAMIC) program.dynamic = (const struct elf_dynamic *)start;
        if (p[i].type == PT_TLS) return failed("it has __thread variables, which inos does not support", NULL, NULL);
        if (p[i].type == PT_LOAD && start < program.start) program.start = start;
        if (p[i].type == PT_LOAD) program.end = start + p[i].memsz;
        if (p[i].type == PT_GNU_RELRO) {
            program.relro_start = start & ~(PAGE - 1);
            program.relro_end = (start + p[i].memsz) & ~(PAGE - 1);
        }
    }
    if (program.dynamic == NULL) return failed("it has no dynamic table", NULL, NULL);
    return read_dynamic(&program);
}

/* The stack canary, for all of them at once (user/start.c does it for the others). */
static void set_guard(void) {
    uint64_t at, guard = 0;
    if (!find_symbol("__stack_chk_guard", NULL, &at)) return;
    if (__syscall3(SYS_GETRANDOM, (long)&guard, sizeof(guard), 0) != (long)sizeof(guard)) {
        guard = __builtin_ia32_rdtsc() * 0x9E3779B97F4A7C15ull;
    }
    *(uint64_t *)at = guard & ~0xFFull;
}

static bool start_program(const struct elf_program_header *headers, uint64_t count) {
    if (!describe_program(headers, count)) return false;
    libraries = &program;
    program.next = &ourselves;
    if (!read_dynamic(&ourselves)) return false;
    if (!load_needed(libraries)) return false;
    for (struct library *l = libraries; l; l = l->next) l->global = true;
    ourselves.relocation_count = 0;             /* done already */
    if (!link_from(libraries, NULL)) return false;
    set_guard();
    return true;
}

static void say(const char *text) {
    __syscall3(SYS_WRITE, 2, (long)text, (long)strlen(text));
}

/* The stack as the kernel made it: argc, argv, NULL, the environment, NULL, and the
   auxiliary vector. Returns where the program begins. */
__attribute__((used)) uint64_t __ld_start(uint64_t *stack) {
    ourselves.base = 0;
    uint64_t self = (uint64_t)&__ehdr_start;
    relocate_self(self);
    ourselves.base = ourselves.start = self;
    ourselves.dynamic = _DYNAMIC;

    int argc = (int)stack[0];
    char **argv = (char **)(stack + 1), **envp = argv + argc + 1, **end = envp;
    set_program_arguments(argc, argv, envp);
    while (*end) end++;
    uint64_t facts[32] = { 0 };
    for (const uint64_t *a = (const uint64_t *)(end + 1); a[0] != AT_NULL; a += 2) if (a[0] < 32) facts[a[0]] = a[1];
    if (facts[AT_BASE] != self) {
        say("ld-inos.so: this is the dynamic linker; the kernel starts it with each program that needs it\n");
        __syscall1(SYS_EXIT, 127);
    }
    secure = facts[AT_SECURE] != 0;
    for (char **e = envp; *e && !secure; e++) {
        if (strncmp(*e, "LD_LIBRARY_PATH=", 16) == 0) library_path = *e + 16;
    }
    if (!start_program((const struct elf_program_header *)facts[AT_PHDR], facts[AT_PHNUM])) {
        say(argc > 0 ? argv[0] : "?");
        say(": cannot start: ");
        say(error);
        say("\n");
        __syscall1(SYS_EXIT, 127);
    }
    return facts[AT_ENTRY];
}

__asm__(".text\n"
        ".global _start\n"
        ".hidden _start\n"
        "_start:\n"
        "    xor %ebp, %ebp\n"              /* the outermost frame */
        "    mov %rsp, %rbx\n"
        "    mov %rsp, %rdi\n"
        "    and $-16, %rsp\n"
        "    call __ld_start\n"
        "    mov %rbx, %rsp\n"              /* the program sees what the kernel gave us */
        "    jmp *%rax\n");
