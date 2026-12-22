/* Every program starts here. The kernel jumps to _start (the ELF entry
   point) with the stack as the System V ABI lays it out: argc at the
   stack pointer, then argv[0..argc-1], NULL, the environment, NULL.

   Programs are position independent and the kernel puts them at a random
   address (ASLR). Code reaches everything relative to where it runs, but
   pointers stored in data (tables of strings, of functions, the GOT) hold
   addresses as linked, from 0. So before anything else, _start adds the
   load address to each of them: the R_X86_64_RELATIVE entries the linker
   left in .rela.dyn, found through the _DYNAMIC table. It fills the stack
   canary (lib/ssp.c) with random bytes. Then it hands
   argc, argv and envp to __libc_start (lib/inos.c), which runs main and
   ends the program with its result. */
#include <stdint.h>
#include "sys/syscall.h"

#define DT_NULL      0
#define DT_RELA      7
#define DT_RELASZ    8
#define DT_RELAENT   9
#define R_X86_64_RELATIVE 8

struct dyn { int64_t tag; uint64_t value; };
struct rela { uint64_t offset, info; int64_t addend; };

/* Runs before relocation: it may use only its arguments and locals
   (nothing through the GOT, no global pointers). Hidden, so the call is
   direct. */
__attribute__((visibility("hidden"), used, no_stack_protector)) void __relocate(uint64_t base, const struct dyn *dynamic) {
    uint64_t rela = 0, size = 0, entry = sizeof(struct rela);
    for (const struct dyn *d = dynamic; d->tag != DT_NULL; d++) {
        if (d->tag == DT_RELA) rela = d->value;
        else if (d->tag == DT_RELASZ) size = d->value;
        else if (d->tag == DT_RELAENT) entry = d->value;
    }
    for (uint64_t at = 0; rela && at + sizeof(struct rela) <= size; at += entry) {
        const struct rela *r = (const struct rela *)(base + rela + at);
        if ((uint32_t)r->info != R_X86_64_RELATIVE) __builtin_trap();   /* none other in a static PIE */
        *(uint64_t *)(base + r->offset) = base + (uint64_t)r->addend;
    }
}

/* The stack canary (item 73), set before any function that checks it
   runs: a frame made with one guard and checked against another would
   end the program. So this frame has no check of its own, and the
   random bytes come straight from the kernel, not through getrandom()
   (a library function, which may have one). */
extern uintptr_t __stack_chk_guard;

__attribute__((visibility("hidden"), used, no_stack_protector)) void __stack_guard_init(void) {
    uintptr_t guard = 0;
    if (__syscall3(SYS_GETRANDOM, (long)&guard, sizeof(guard), 0) != (long)sizeof(guard)) {
        uint32_t low, high;                     /* no random source: the time will do */
        __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
        guard = ((uint64_t)high << 32 | low) * 0x9E3779B97F4A7C15ull;
    }
    __stack_chk_guard = guard & ~(uintptr_t)0xFF;   /* a 0 byte stops string overflows */
}

__asm__(".text\n"
        ".global _start\n"
        "_start:\n"
        "    xor %ebp, %ebp\n"              /* the outermost frame */
        "    mov %rsp, %rbx\n"              /* keep the kernel's stack pointer */
        "    and $-16, %rsp\n"
        "    lea __image_start(%rip), %rdi\n"  /* where we were loaded (linked at 0) */
        "    lea _DYNAMIC(%rip), %rsi\n"
        "    call __relocate\n"
        "    call __stack_guard_init\n"
        "    mov (%rbx), %rdi\n"            /* argc */
        "    lea 8(%rbx), %rsi\n"           /* argv */
        "    lea 8(%rsi,%rdi,8), %rdx\n"    /* envp: after argv's NULL */
        "    call __libc_start\n"
        "    ud2\n");
