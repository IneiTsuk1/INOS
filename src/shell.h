#pragma once
#include "path.h"
#include "thread.h"
#include <stdbool.h>
#include <stddef.h>

/* What a command needs before it can run. */
enum needs { NEEDS_NOTHING, NEEDS_DISK, NEEDS_FILES };

/* One shell command. argv[0] is the command's own name. */
struct command {
    const char *name;
    const char *usage;              /* how to type it, for help and errors */
    const char *about;              /* what it does, in one line           */
    enum needs needs;
    void (*run)(int argc, char **argv);
};

/* The command tables, each ending with an entry whose name is NULL. */
extern const struct command system_commands[];   /* cmd_system.c */
extern const struct command file_commands[];     /* cmd_files.c  */
extern const struct command text_commands[];     /* cmd_text.c   */
extern const struct command edit_commands[];     /* edit.c       */
extern const struct command tar_commands[];      /* tar.c        */
extern const struct command net_commands[];      /* cmd_net.c (step 46) */
extern const struct command gfx_commands[];      /* cmd_gfx.c (step 52) */
extern const struct command perf_commands[];     /* cmd_perf.c */

#define MAX_ARGS 256                /* words after * and {1..9} are expanded */

/* The working directory: where paths that do not start with '/' begin. */
const char *shell_cwd(void);
void shell_set_cwd(const char *path);

/* Turn a path typed by the user into a full path (PATH_MAX bytes), using
   the working directory. Prints an error and returns false if too long. */
bool shell_path(const char *input, char *out);

/* Print "Usage: ..." for the command called `name`. Counts as failing. */
void shell_usage(const char *name);

/* Report an error: printed on the screen even when the command's output
   goes into a pipe or a file, and it makes "&&" stop. */
void shell_error(const char *format, ...);

/* Mark the command as failed without printing anything (grep finding nothing). */
void shell_failed(void);

/* Parse a whole number, maybe negative (up to about 100000). False if
   `text` is not one. */
bool shell_parse_int(const char *text, int *out);

/* A program's exit code: 0 worked, anything else failed. $? shows it. */
void shell_exit_status(int code);

/* If something is piped into the command that is running ("ls | run
   upper"), point *data and *length at it and return true. */
bool shell_piped_input(const char **data, size_t *length);

/* Print on the screen even when the output goes into a pipe or a file,
   for questions such as rm -i's "remove x? (y/n)". */
void shell_screen(const char *format, ...);

/* The command's input: a copy of what came down the pipe ("ls | grep x"),
   or else lines typed on the keyboard until Ctrl+D. kmalloc'd, with a '\0'
   at the end; the caller kfrees it. NULL if Ctrl+C cancelled it. */
char *shell_read_input(void);

/* Write `length` bytes to the file the user called `name`, replacing what
   it held, or adding to the end with `append`. Makes the file if needed.
   Prints an error and returns false if it cannot. (cmd_files.c) */
bool shell_write_file(const char *name, const char *data, size_t length, bool append);

/* "run A | run B | run C": programs that run at once, each one's output
   going down a kernel pipe into the next (cmd_system.c). The first reads
   what was piped into the line, or the keyboard; the last prints as the
   shell does, so "> file" and the screen work as for any command. */
struct shell_program {
    char path[PATH_MAX];            /* found already: the program's file */
    char args[ARGS_MAX];            /* the text after its name */
};
bool shell_program_path(const char *name, char *path);
/* Run one program and wait for it, as "run" does: argv[0] is "run". */
void shell_run_program(int argc, char **argv);

/* A command that is only the program of the same name, /bin/argv[0]. */
void shell_run_same(int argc, char **argv);
void shell_run_programs(const struct shell_program *programs, int count);

/* Join argv[from] to argv[argc - 1] with spaces, into `out` (`size` bytes). */
void shell_join(int argc, char **argv, int from, char *out, size_t size);

/* Say how to repair a machine whose desktop does not start (`recovery`). */
void shell_recovery_help(void);

/* Read commands from the keyboard and run them. Never returns.
   `have_disk` and `have_files` say whether the disk and file commands can be used. */
void shell_run(bool have_disk, bool have_files);

/* Run the commands in /tests/selftest.sh, print PASS or FAIL, and end
   QEMU through its isa-debug-exit device (make test). Never returns. */
__attribute__((noreturn)) void shell_selftest(bool have_disk, bool have_files);
