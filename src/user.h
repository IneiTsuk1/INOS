#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

struct thread;

/* Where user programs live in the address space. */
#define USER_CODE_START 0x0000000000400000ull   /* 4 MiB                    */
#define USER_STACK_TOP  0x00007FFFFFFFF000ull   /* near the top of the lower half */
#define USER_STACK_SIZE (16 * 1024)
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
};

/* Load an ELF program and start a thread that runs it in user mode.
   `args` is the text the program can ask for with the args system call,
   `cwd` the directory its relative paths start from, and `io` where its
   standard input and output go. Returns the thread's id, or -1 if the
   program could not be loaded. */
/* Switch stack randomisation on or off for programs started from now on. */
void user_set_aslr(bool on);
bool user_aslr(void);

int user_run_program(const char *name, const uint8_t *elf, size_t size, const char *args,
                     const char *cwd, const struct program_io *io);
