#include <stdbool.h>
#include "user.h"
#include "caps.h"
#include "fpu.h"
#include "elf.h"
#include "thread.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "string.h"
#include "lock.h"
#include "heap.h"
#include "syscall.h"
#include "random.h"
#include "tlb.h"
#include "trace.h"
#include "gdt.h"
#include "idt.h"
#include "signal.h"
#include "mmap.h"
#include "vfs.h"
#include "vdata.h"
#include "inos/errno.h"

/* In usermode.asm. */
__attribute__((noreturn)) void enter_user_mode(uint64_t rip, uint64_t rsp);

/* Map `size` bytes of fresh, zeroed memory at `virt` for user mode. */
static bool map_user_memory(uint64_t space, uint64_t virt, uint64_t size, uint64_t flags) {
    for (uint64_t offset = 0; offset < size; offset += PAGE_SIZE) {
        uint64_t frame = pmm_alloc_page_for(PAGE_USER);
        if (frame == 0) return false;
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        if (!vmm_map_user(space, virt + offset, frame, flags | PTE_USER)) {
            pmm_free_page(frame);
            return false;
        }
    }
    return true;
}

/* The new thread starts here, in the kernel, then leaves for user mode. */
static void user_thread_entry(void *arg) {
    uint64_t entry = (uint64_t)arg;      /* each program has its own entry point */
    enter_user_mode(entry, thread_current()->initial_rsp);
}

/* ---- Arguments and environment ------------------------------------------ */

/* Make program_args from a name, an argument line (split at spaces) and
   "NAME=value\n" lines. False if out of memory or too long. */
static bool program_args_from_text(struct program_args *pa, const char *name, const char *args,
                                   const char *env) {
    size_t length = strlen(name) + 1 + strlen(args) + 1 + strlen(env) + 1;
    if (length > ARG_MAX) return false;
    char *out = kmalloc(length);
    if (out == NULL) return false;
    pa->strings = out;
    pa->argc = pa->envc = 0;
    size_t at = 0;
    memcpy(out, name, strlen(name) + 1);         /* argv[0]: the program's name */
    at += strlen(name) + 1;
    pa->argc = 1;
    for (const char *c = args; *c;) {            /* then the arguments, split at spaces */
        while (*c == ' ') c++;
        if (*c == '\0') break;
        while (*c && *c != ' ') out[at++] = *c++;
        out[at++] = '\0';
        pa->argc++;
    }
    for (const char *c = env; *c;) {             /* then "NAME=value" lines */
        if (*c == '\n') {
            c++;
            continue;
        }
        while (*c && *c != '\n') out[at++] = *c++;
        out[at++] = '\0';
        pa->envc++;
    }
    pa->length = (uint32_t)at;
    return true;
}

void program_args_free(struct program_args *pa) {
    kfree(pa->strings);
    pa->strings = NULL;
}

/* Put argc, argv and envp on the new program's stack, in its top page
   (mapped by load_image), as the System V ABI lays them out: at the
   stack pointer, argc; above it argv[0..argc-1], NULL, envp[...], NULL;
   the strings above those. Returns the stack pointer, or 0 if it does not
   fit. */
static uint64_t place_args(uint64_t space, uint64_t stack_top, const struct program_args *pa,
                           const struct elf_image *image, bool secure) {
    const uint64_t facts[][2] = {               /* the auxiliary vector: for the dynamic linker */
        { AT_PHDR, image->headers }, { AT_PHENT, sizeof(struct elf_program_header) },
        { AT_PHNUM, image->header_count }, { AT_PAGESZ, PAGE_SIZE }, { AT_BASE, image->interpreter },
        { AT_ENTRY, image->program_entry }, { AT_SECURE, secure }, { AT_NULL, 0 },
    };
    uint64_t page = stack_top - PAGE_SIZE;
    uint8_t *base = phys_to_virt(vmm_translate_user(space, page));
    uint64_t pointers = (uint64_t)(pa->argc + pa->envc + 3) * 8 + sizeof(facts);
    uint64_t strings_at = (stack_top - pa->length) & ~7ull;
    uint64_t sp = (strings_at - pointers) & ~15ull;
    if (sp < page + 128) return 0;               /* E2BIG: leave room for the first call */
    memcpy(base + (strings_at - page), pa->strings, pa->length);
    uint64_t *slot = (uint64_t *)(base + (sp - page));
    *slot++ = pa->argc;
    uint64_t at = strings_at;
    const char *s = pa->strings;
    for (uint32_t i = 0; i < pa->argc + pa->envc; i++) {
        if (i == pa->argc) *slot++ = 0;          /* the end of argv */
        *slot++ = at;
        size_t n = strlen(s) + 1;
        s += n;
        at += n;
    }
    if (pa->envc == 0) *slot++ = 0;
    *slot++ = 0;                                 /* the end of envp */
    memcpy(slot, facts, sizeof(facts));
    return sp;
}

/* t->args and t->env, for spawn and for ps: the arguments after argv[0]
   joined by spaces, and the environment as "NAME=value\n" lines. */
static void keep_args_text(struct thread *t, const struct program_args *pa) {
    const char *s = pa->strings;
    size_t a = 0, e = 0;
    memset(t->args, 0, ARGS_MAX);
    memset(t->env, 0, ENV_MAX);
    for (uint32_t i = 0; i < pa->argc + pa->envc; i++) {
        size_t n = strlen(s);
        if (i >= 1 && i < pa->argc && a + n + 2 < ARGS_MAX) {
            if (a) t->args[a++] = ' ';
            memcpy(t->args + a, s, n);
            a += n;
        } else if (i >= pa->argc && e + n + 2 < ENV_MAX) {
            memcpy(t->env + e, s, n);
            e += n;
            t->env[e++] = '\n';
        }
        s += n + 1;
    }
}

static uint64_t memory_limit = RLIM_INFINITY;

void user_set_memory_limit(uint64_t bytes) {
    memory_limit = bytes;
}

uint64_t user_memory_limit(void) {
    return memory_limit;
}

/* The POSIX facts a new program starts with: root, umask 022, its own
   session and group, the default limits. */
static void user_process_defaults(struct thread *t) {
    t->uid = t->euid = t->gid = t->egid = 0;     /* root, unless user_run_program says otherwise */
    t->umask = 022;
    t->sid = t->id;
    vm_new_layout(t);
    t->heap_limit = USER_HEAP_MAX * PAGE_SIZE;
    for (int i = 0; i < RLIMIT_NLIMITS; i++) {
        t->limits[i].rlim_cur = t->limits[i].rlim_max = RLIM_INFINITY;
    }
    t->limits[RLIMIT_NOFILE].rlim_cur = t->limits[RLIMIT_NOFILE].rlim_max = MAX_FILES;
    t->limits[RLIMIT_DATA].rlim_cur = t->limits[RLIMIT_DATA].rlim_max = t->heap_limit;
    t->limits[RLIMIT_STACK].rlim_cur = t->limits[RLIMIT_STACK].rlim_max = USER_STACK_SIZE;
    t->limits[RLIMIT_AS].rlim_cur = t->limits[RLIMIT_AS].rlim_max = memory_limit;
}

/* ASLR (step 41): put each program's stack somewhere new, so an attack
   cannot rely on knowing where its buffers or return addresses are. */
static bool aslr = true;

void user_set_aslr(bool on) {
    aslr = on;
}

bool user_aslr(void) {
    return aslr;
}

/* A stack top a random whole number of pages below USER_STACK_TOP. */
static uint64_t pick_stack_top(void) {
    if (!aslr) return USER_STACK_TOP;
    uint64_t pages = USER_STACK_RANDOM / PAGE_SIZE;         /* 65536: a power of two */
    return USER_STACK_TOP - (random_u64() & (pages - 1)) * PAGE_SIZE;
}

/* Load an ELF program into a new address space, with a stack and a PCID.
   False (and nothing kept) if it cannot be loaded. */
static bool load_image(const struct vfs_node *file, uint64_t *space_out, int *pcid_out,
                       uint64_t *stack_top_out, struct elf_image *image) {
    /* Every program gets an address space of its own. */
    uint64_t space = vmm_create_address_space();
    if (space == 0) return false;

    /* And a PCID, to tag its TLB entries (step 44). */
    int pcid = 0;
    if (tlb_have_pcid() && (pcid = pcid_alloc()) < 0) {
        vmm_free_address_space(space);
        return false;
    }

    uint64_t stack_top = pick_stack_top();
    if (!elf_load(space, file, image) ||
        !map_user_memory(space, stack_top - PAGE_SIZE, PAGE_SIZE,
                         PTE_WRITABLE | PTE_NO_EXECUTE) ||
        !vdata_map(space)) {
        vm_free_list(image->areas);
        vmm_free_address_space(space);
        if (pcid) pcid_free(pcid);
        return false;
    }
    *space_out = space;
    *pcid_out = pcid;
    *stack_top_out = stack_top;
    return true;
}

int64_t user_exec(struct thread *t, const struct vfs_node *file, const struct program_app *app,
                  struct program_args *pa, const char *name) {
    uint64_t space, stack_top;
    int pcid;
    struct elf_image image;
    if (!load_image(file, &space, &pcid, &stack_top, &image)) return -ENOEXEC;
    uint64_t sp = place_args(space, stack_top, pa, &image, caps_secure_start(t, file));
    if (sp == 0) {
        vm_free_list(image.areas);
        vmm_free_address_space(space);
        if (pcid) pcid_free(pcid);
        return -E2BIG;
    }
    size_t name_length = strlen(name);          /* and no more: it ends in its caller's stack */
    if (name_length > sizeof(t->name) - 1) name_length = sizeof(t->name) - 1;
    memset(t->name, 0, sizeof(t->name));
    memcpy(t->name, name, name_length);

    /* Switch this thread to the new address space, with interrupts off so
       no switch comes in between; then the old one can go. */
    vm_sync_all(t);                             /* the old program's shared file mappings */
    bool locked = vm_enter(t);                  /* a debugger may be looking */
    uint64_t old_space = t->address_space;
    int old_pcid = t->pcid;
    uint64_t flags = interrupts_off();
    t->address_space = space;
    t->pcid = pcid;
    t->tlb_cpus = 0;
    tlb_switch_to(t);
    interrupts_restore(flags);
    vmm_free_address_space(old_space);
    if (old_pcid) pcid_free(old_pcid);

    /* What belonged to the old program's memory is gone with it. POSIX:
       caught signals go back to their default (the handlers are gone);
       ignored ones stay ignored; the mask and pending signals stay. */
    t->user_stack_top = stack_top;
    t->fs_base = t->gs_base = 0;
    fpu_exec();                                 /* no floating-point state yet */
    for (int sig = 1; sig < NSIG; sig++) {
        struct signal_action *a = &t->signal_actions[sig];
        uint64_t keep = a->handler == SIG_IGN ? SIG_IGN : SIG_DFL;
        memset(a, 0, sizeof(*a));
        a->handler = keep;
    }
    t->signal_depth = 0;
    t->saved_mask_valid = false;
    t->altstack_sp = t->altstack_size = 0;
    caps_new_program(t, file, app);
    user_exec_reset(t);
    t->areas = image.areas;                           /* the new program's segments */
    t->image_pages = image.loaded;
    t->resident_pages = image.loaded + 1;             /* and the stack's top page */
    trace_exec(t);
    vm_leave(t, locked);
    keep_args_text(t, pa);
    program_args_free(pa);                      /* nor to free these */
    syscall_put_borrowed(t);                    /* this call never returns to give them back */
    syscall_close_on_exec(t);                   /* descriptors marked FD_CLOEXEC */
    /* The program's FS and GS bases start at 0, as for a new program. */
    (void)interrupts_off();                     /* until the program runs */
    __asm__ volatile ("wrmsr" : : "c"(0xC0000100), "a"(0), "d"(0));   /* FS base */
    __asm__ volatile ("wrmsr" : : "c"(0xC0000102), "a"(0), "d"(0));   /* the program's GS base */
    /* execve ends here, not in syscall_dispatch. Without this the program would
       count as inside a system call for good: never swapped, and slow to kill. */
    __atomic_sub_fetch(&t->in_syscall, 1, __ATOMIC_SEQ_CST);
    if (trace_active(t)) {                      /* the debugger sees it before its first instruction */
        struct interrupt_frame first = { .rip = image.entry, .cs = USER_CODE | 3, .rflags = 0x202, .rsp = sp,
                                         .ss = USER_DATA | 3 };
        trace_exec_done(&first);
        thread_check_limits();
        signal_deliver(&first);
        trace_leave(&first, false);
        enter_user_frame(&first);
    }
    enter_user_mode(image.entry, sp);                 /* interrupts go back on with its RFLAGS */
}

int user_run_program(const char *name, const struct vfs_node *file, const struct program_app *app,
                     const char *args, const char *cwd, const struct program_io *io) {
    /* The program gets its own copy of the piped input: the shell frees
       its copy as soon as the program has started. */
    char *input = NULL;
    if (io->input) {
        input = kmalloc(io->input_length + 1);
        if (input == NULL) return -1;
        memcpy(input, io->input, io->input_length);
    }
    struct program_args pa;
    if (!program_args_from_text(&pa, name, args, io->env)) {
        kfree(input);
        return -1;
    }
    uint64_t space, stack_top, sp = 0;
    int pcid;
    struct elf_image image;
    if (!load_image(file, &space, &pcid, &stack_top, &image)) {
        program_args_free(&pa);
        kfree(input);
        return -1;
    }
    sp = place_args(space, stack_top, &pa, &image, false);

    /* Paused, so it cannot start on another CPU before it knows its
       address space. (Turning interrupts off here would only stop this CPU.) */
    struct thread *t = sp ? thread_create_paused(name, user_thread_entry, (void *)image.entry) : NULL;
    if (t) {
        t->initial_rsp = sp;
        keep_args_text(t, &pa);
        t->address_space = space;
        t->areas = image.areas;                       /* freed with the thread (vm_forget) */
        t->image_pages = image.loaded;
        t->resident_pages = image.loaded + 1;         /* and the stack's top page */
        t->user_stack_top = stack_top;
        t->pcid = pcid;
        size_t length = strlen(cwd);
        if (length > PATH_MAX - 1) length = PATH_MAX - 1;
        memcpy(t->cwd, cwd, length);
        t->prints_for = io->prints_for;
        t->input = input;
        t->input_length = io->input_length;
        t->keyboard_input = io->keyboard && input == NULL;
        t->exit_code = io->exit_code;
        t->times = io->times;
        cpu_times_get(t->times);
    }
    program_args_free(&pa);
    if (t == NULL) {
        kfree(input);
        vm_free_list(image.areas);
        vmm_free_address_space(space);
        if (pcid) pcid_free(pcid);
        return -1;
    }
    int id = t->id;             /* once it runs, it may end and be freed at any time */
    t->group = id;              /* a group of its own, unless spawn changes it */
    user_process_defaults(t);
    /* It runs as whoever started it: a program that spawns another passes
       on its user and group (and umask); the kernel shell, a kernel thread,
       is root. */
    struct thread *creator = process_current();
    if (creator) {
        caps_inherit(creator, t);
        if (creator->address_space != 0) t->umask = creator->umask;
    }
    bool ok = syscall_open_standard(t) && (io->setup == NULL || io->setup(t, io->setup_arg));
    if (ok) {
        caps_new_program(t, file, app);  /* last: nothing above may undo it */
        thread_resume(t);
        return id;
    }
    thread_discard(t);          /* out of memory: the idle thread frees it all */
    return -1;
}

/* A new program image: forget the old one's mappings (none yet beyond the heap). */
__attribute__((weak)) void user_exec_reset(struct thread *t) { (void)t; }
