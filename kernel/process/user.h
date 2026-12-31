#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

struct thread;

/* Where user programs live in the address space. */
#define USER_CODE_START 0x0000000000400000ull   /* 4 MiB                    */
#define USER_STACK_TOP  0x00007FFFFFFFF000ull   /* near the top of the lower half */
/* The stack may grow to 1 MiB, a page at a time as the program touches
   it (demand paging, mmap.c); only its top page is there at the start. */
#define USER_STACK_SIZE (1024 * 1024)
/* Below every stack, this much is never mapped (mmap stops at MMAP_END,
   further down): a fault there is reported as a stack overflow. */
#define USER_STACK_GUARD (1024 * 1024)
/* The heap (SYS_MEMORY): up to 256 MiB, also mapped as it is touched. */
#define USER_HEAP_START 0x10000000ull
#define USER_HEAP_MAX   65536ull                 /* pages */
/* Where it starts moves by up to 256 MiB too (vm_new_layout), so it ends by here. */
#define USER_HEAP_LIMIT (USER_HEAP_START + 2 * USER_HEAP_MAX * 4096)
/* mmap regions go here, upward, when the program names no address. */
#define MMAP_BASE 0x0000100000000000ull          /* 16 TiB */
#define MMAP_END  (USER_STACK_LOWEST - USER_STACK_GUARD)
/* ASLR (step 41): each program's stack ends up to this far below
   USER_STACK_TOP, at a random page: 65536 places, 16 bits of chance. */
#define USER_STACK_RANDOM (256ull * 1024 * 1024)
/* So a program's own code and data must end below here. */
#define USER_STACK_LOWEST (USER_STACK_TOP - USER_STACK_RANDOM - USER_STACK_SIZE)
#define USER_SPACE_END  0x0000800000000000ull   /* the lower half ends here */

/* Where a program's standard input and output go (step 28). */
struct program_io {
    struct thread *prints_for;      /* print as this thread; NULL: on the screen  */
    const char *input;              /* standard input from a pipe or file, or NULL */
    size_t input_length;
    bool keyboard;                  /* no input: read standard input from the keyboard */
    const char *env;                /* exported variables, "NAME=value\n" lines    */
    int *exit_code;                 /* where exit() puts its code, or NULL        */
    /* Called with the new thread before it first runs (spawn uses it to
       pass on files): false stops it from running at all. Optional. */
    bool (*setup)(struct thread *t, void *arg);
    void *setup_arg;
    struct cpu_times *times;        /* add its CPU time here when it ends (time), or NULL */
};

/* A program's arguments and environment, as its main(argc, argv, envp)
   gets them: `argc` strings and then `envc` "NAME=value" strings, each
   ending in '\0', one after another in `strings` (from kmalloc). They go
   on the new program's stack, so all of it must fit in one page with the
   pointers to it (ARG_MAX). */
#define ARG_MAX 4096
struct program_args {
    char *strings;
    uint32_t argc, envc;
    uint32_t length;                /* bytes in strings */
};

/* Make program_args from a name, an argument line (split at spaces) and
   "NAME=value\n" lines. False if out of memory or too long. */
bool program_args_from_text(struct program_args *pa, const char *name, const char *args,
                            const char *env);
void program_args_free(struct program_args *pa);

/* exec: replace the running program `t` with the program in `file`, in
   a new address space, and jump to its start. `app` is the program's
   (manifest_find_program). Returns (-errno) only if
   it could not be loaded: then the old program goes on. */
struct vfs_node;
struct program_app;
int64_t user_exec(struct thread *t, const struct vfs_node *file, const struct program_app *app,
                  struct program_args *pa, const char *name);

/* The POSIX facts a new program starts with: root, umask 022, its own
   session and group, the default limits. */
void user_process_defaults(struct thread *t);

/* Go to user mode at the system call (or interrupt) return in `frame`:
   fork's child starts here. In usermode.asm. */
struct interrupt_frame;
__attribute__((noreturn)) void enter_user_frame(const struct interrupt_frame *frame);

/* Forget a program's memory regions on exec (mmap.c). */
void user_exec_reset(struct thread *t);

/* Load an ELF program and start a thread that runs it in user mode.
   `args` is the text the program can ask for with the args system call,
   `cwd` the directory its relative paths start from, and `io` where its
   standard input and output go. Returns the thread's id, or -1 if the
   program could not be loaded. */
/* Switch stack randomisation on or off for programs started from now on. */
void user_set_aslr(bool on);

/* The memory limit (RLIMIT_AS, bytes) programs started from the shell get
   (ulimit -v); RLIM_INFINITY for none. Programs pass theirs on to their
   children (fork and spawn). */
void user_set_memory_limit(uint64_t bytes);
uint64_t user_memory_limit(void);
bool user_aslr(void);

/* Its pages are read from `file` as it runs (demand loading, mmap.c).
   `app`: as for user_exec. */
int user_run_program(const char *name, const struct vfs_node *file, const struct program_app *app,
                     const char *args, const char *cwd, const struct program_io *io);
