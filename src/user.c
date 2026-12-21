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

int user_run_program(const char *name, const uint8_t *elf, size_t size, const char *args,
                     const char *cwd, const struct program_io *io) {
    /* The program gets its own copy of the piped input: the shell frees
       its copy as soon as the program has started. */
    char *input = NULL;
    if (io->input) {
        input = kmalloc(io->input_length + 1);
        if (input == NULL) return -1;
        memcpy(input, io->input, io->input_length);
    }
    /* Every program gets an address space of its own. */
    uint64_t space = vmm_create_address_space();
    if (space == 0) {
        kfree(input);
        return -1;
    }

    /* And a PCID, to tag its TLB entries (step 44). */
    int pcid = 0;
    if (tlb_have_pcid() && (pcid = pcid_alloc()) < 0) {
        kfree(input);
        vmm_free_address_space(space);
        return -1;
    }

    uint64_t entry;
    uint64_t stack_top = pick_stack_top();
    if (!elf_load(space, elf, size, &entry) ||
        !map_user_memory(space, stack_top - USER_STACK_SIZE, USER_STACK_SIZE,
                         PTE_WRITABLE | PTE_NO_EXECUTE)) {
        kfree(input);
        vmm_free_address_space(space);
        if (pcid) pcid_free(pcid);
        return -1;
    }

    /* Paused, so it cannot start on another CPU before it knows its
       address space. (Turning interrupts off here would only stop this CPU.) */
    struct thread *t = thread_create_paused(name, user_thread_entry, (void *)entry);
    if (t) {
        t->address_space = space;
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
        vmm_free_address_space(space);
        if (pcid) pcid_free(pcid);
        return -1;
    }
    int id = t->id;             /* once it runs, it may end and be freed at any time */
    if (syscall_open_standard(t)) thread_resume(t);
    else thread_discard(t);     /* out of memory: the idle thread frees it all */
    return id;
}
