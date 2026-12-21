#include <stdbool.h>
#include "user.h"
#include "elf.h"
#include "thread.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "string.h"
#include "print.h"
#include "lock.h"
#include "heap.h"
#include "syscall.h"
#include "random.h"
#include "tlb.h"
#include "mmap.h"
#include "vfs.h"

/* In usermode.asm. */
void enter_user_mode(uint64_t rip, uint64_t rsp);

/* Map `size` bytes of fresh, zeroed memory at `virt` for user mode. */
static bool map_user_memory(uint64_t space, uint64_t virt, uint64_t size, uint64_t flags) {
    for (uint64_t offset = 0; offset < size; offset += PAGE_SIZE) {
        uint64_t frame = pmm_alloc();
        if (frame == 0) return false;
        memset(phys_to_virt(frame), 0, PAGE_SIZE);
        vmm_map_user(space, virt + offset, frame, flags | PTE_USER);
    }
    return true;
}

/* The new thread starts here, in the kernel, then leaves for user mode. */
static void user_thread_entry(void *arg) {
    uint64_t entry = (uint64_t)arg;      /* each program has its own entry point */
    enter_user_mode(entry, thread_current()->user_stack_top);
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
                       uint64_t *entry, uint64_t *stack_top_out, struct vm_area **areas,
                       uint64_t *loaded) {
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
    *areas = NULL;
    if (!elf_load(space, file, entry, areas, loaded) ||
        !map_user_memory(space, stack_top - PAGE_SIZE, PAGE_SIZE,
                         PTE_WRITABLE | PTE_NO_EXECUTE)) {
        vm_free_list(*areas);
        vmm_free_address_space(space);
        if (pcid) pcid_free(pcid);
        return false;
    }
    *space_out = space;
    *pcid_out = pcid;
    *stack_top_out = stack_top;
    return true;
}

void user_exec(struct thread *t, const struct vfs_node *file, const char *args, const char *name) {
    uint64_t space, entry, stack_top;
    int pcid;
    struct vm_area *areas;
    uint64_t loaded;
    if (!load_image(file, &space, &pcid, &entry, &stack_top, &areas, &loaded)) return;
    memcpy(t->name, name, sizeof(t->name) - 1);
    t->name[sizeof(t->name) - 1] = '\0';

    /* Switch this thread to the new address space, with interrupts off so
       no switch comes in between; then the old one can go. */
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

    /* What belonged to the old program's memory is gone with it. */
    t->user_stack_top = stack_top;
    t->heap_pages = 0;
    t->fs_base = t->gs_base = 0;
    memset(t->signal_handlers, 0, sizeof(t->signal_handlers));
    t->in_signal_handler = false;
    user_exec_reset(t);
    t->areas = areas;                           /* the new program's segments */
    t->page_faults = 0;
    t->image_pages = loaded;
    size_t length = strlen(args);
    if (length > ARGS_MAX - 1) length = ARGS_MAX - 1;
    memset(t->args, 0, ARGS_MAX);
    memcpy(t->args, args, length);
    /* The program's FS and GS bases start at 0, as for a new program. */
    flags = interrupts_off();
    __asm__ volatile ("wrmsr" : : "c"(0xC0000100), "a"(0), "d"(0));   /* FS base */
    __asm__ volatile ("wrmsr" : : "c"(0xC0000102), "a"(0), "d"(0));   /* the program's GS base */
    enter_user_mode(entry, stack_top);          /* interrupts go back on with its RFLAGS */
    (void)flags;
}

int user_run_program(const char *name, const struct vfs_node *file, const char *args,
                     const char *cwd, const struct program_io *io) {
    /* The program gets its own copy of the piped input: the shell frees
       its copy as soon as the program has started. */
    char *input = NULL;
    if (io->input) {
        input = kmalloc(io->input_length + 1);
        if (input == NULL) return -1;
        memcpy(input, io->input, io->input_length);
    }
    uint64_t space, entry, stack_top;
    int pcid;
    struct vm_area *areas;
    uint64_t loaded;
    if (!load_image(file, &space, &pcid, &entry, &stack_top, &areas, &loaded)) {
        kfree(input);
        return -1;
    }

    /* Paused, so it cannot start on another CPU before it knows its
       address space. (Turning interrupts off here would only stop this CPU.) */
    struct thread *t = thread_create_paused(name, user_thread_entry, (void *)entry);
    if (t) {
        t->address_space = space;
        t->areas = areas;                       /* freed with the thread (vm_forget) */
        t->image_pages = loaded;
        t->user_stack_top = stack_top;
        t->pcid = pcid;
        size_t length = strlen(args);
        if (length > ARGS_MAX - 1) length = ARGS_MAX - 1;
        memcpy(t->args, args, length);          /* thread_create zeroed the rest */
        length = strlen(cwd);
        if (length > PATH_MAX - 1) length = PATH_MAX - 1;
        memcpy(t->cwd, cwd, length);
        length = strlen(io->env);
        if (length > ENV_MAX - 1) length = ENV_MAX - 1;
        memcpy(t->env, io->env, length);
        t->prints_for = io->prints_for;
        t->input = input;
        t->input_length = io->input_length;
        t->keyboard_input = io->keyboard && input == NULL;
        t->exit_code = io->exit_code;
    }
    if (t == NULL) {
        kfree(input);
        vm_free_list(areas);
        vmm_free_address_space(space);
        if (pcid) pcid_free(pcid);
        return -1;
    }
    int id = t->id;             /* once it runs, it may end and be freed at any time */
    t->group = id;              /* a group of its own, unless spawn changes it */
    bool ok = syscall_open_standard(t) && (io->setup == NULL || io->setup(t, io->setup_arg));
    if (ok) {
        thread_resume(t);
        return id;
    }
    thread_discard(t);          /* out of memory: the idle thread frees it all */
    return -1;
}

/* A new program image: forget the old one's mappings (none yet beyond the heap). */
__attribute__((weak)) void user_exec_reset(struct thread *t) { (void)t; }
