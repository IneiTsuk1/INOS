#pragma once
#include "path.h"
#include "thread.h"
#include <stdbool.h>
#include <stddef.h>

/* What a command needs before it can run, and whether it reads what is
   piped into it. In a pipeline, a command with READS_INPUT runs in a thread
   of its own, beside the others: it may not keep anything in static data.
   One without it runs on the shell's own thread, one after another, and
   its end of the pipe is closed at once. */
enum needs { NEEDS_NOTHING = 0, NEEDS_DISK = 1, NEEDS_FILES = 2, READS_INPUT = 4 };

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
extern const struct command process_commands[];  /* cmd_process.c */
extern const struct command disk_commands[];     /* cmd_disk.c */
extern const struct command hardware_commands[]; /* cmd_hardware.c */
extern const struct command demo_commands[];     /* cmd_demo.c */
extern const struct command file_commands[];     /* cmd_files.c  */
extern const struct command text_commands[];     /* cmd_text.c   */
extern const struct command edit_commands[];     /* edit.c       */
extern const struct command tar_commands[];      /* tar.c        */
extern const struct command net_commands[];      /* cmd_net.c (step 46) */
extern const struct command gfx_commands[];      /* cmd_gfx.c (step 52) */
extern const struct command perf_commands[];     /* cmd_perf.c */
extern const struct command sched_commands[];    /* cmd_sched.c */
extern const struct command memory_commands[];   /* cmd_memory.c */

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

/* The same without a sign, and for a hexadecimal address, with or without 0x. */
bool shell_parse_number(const char *text, uint32_t *out);
bool shell_parse_address(const char *text, uint64_t *out);

/* Run fn(id, arg) for every live thread whose id or name is `who`. Returns
   for how many it was true. */
int shell_for_threads(const char *who, bool (*fn)(int id, int arg), int arg);

/* A program's exit code: 0 worked, anything else failed. $? shows it. */
void shell_exit_status(int code);

/* For a command that runs a program: the pipes the program should read
   from and write to, each NULL if there is none. shell_close_input lets go
   of the command's own reading end once the program has it, so that the
   command before sees when the program stops reading. */
struct pipe;
void shell_pipes(struct pipe **in, struct pipe **out);
void shell_close_input(void);

/* If the command that is running has input in memory ("run upper < f"),
   point *data and *length at it and return true. Also true, with nothing
   in it, if its pipe is closed already. False: the keyboard. */
bool shell_given_input(const char **data, size_t *length);

/* Was Ctrl+C pressed? True once for each press, in every command of the
   pipeline that asks. */
bool shell_interrupted(void);

/* Should this command stop early? True from the first Ctrl+C on, or once
   nobody reads its output any more ("cat big | head -1"). */
bool shell_stopped(void);

/* Throw away the keys typed so far (a Ctrl+C is among them), unless
   another command of the pipeline is reading the keyboard. */
void shell_drop_keys(void);

/* Print on the screen even when the output goes into a pipe or a file,
   for questions such as rm -i's "remove x? (y/n)". */
void shell_screen(const char *format, ...);

/* Text a command reads bit by bit: a file, or its input. That is what
   comes down the pipe, as it comes, or "< file", or else lines typed on
   the keyboard until Ctrl+D. */
struct shell_input {
    char *data;                     /* read and not used yet: from start to end */
    size_t start, end, capacity;
    bool allocated;                 /* data is from kmalloc */
    bool keyboard;
    bool ended;                     /* nothing comes after what is in data */
    bool cancelled;                 /* it ended early (shell_stopped, or an error) */
};

/* Open the file the user called `name`, or the command's input if that is
   NULL. Prints an error, starting with `command`, and returns false if it
   cannot. Close it afterwards. */
bool shell_input_open(struct shell_input *in, const char *command, const char *name);
void shell_input_close(struct shell_input *in);

/* The next piece of text, at least one byte, or the next line, without its
   '\n'. It stays there until the next call. False at the end. */
bool shell_input_piece(struct shell_input *in, const char **text, size_t *length);
bool shell_input_line(struct shell_input *in, const char **line, size_t *length);

/* A key for a command that asks for one while others may run (less). */
int shell_get_key(void);

/* Write `length` bytes to the file the user called `name`, replacing what
   it held, or adding to the end with `append`. Makes the file if needed.
   Prints an error and returns false if it cannot. (cmd_files.c) */
bool shell_write_file(const char *name, const char *data, size_t length, bool append);

/* Run one program and wait for it, as "run" does: argv[0] is "run". */
void shell_run_program(int argc, char **argv);

/* Copy the exported variables, for the programs that start from now on. */
void shell_save_environment(void);

/* A command that is only the program of the same name, /bin/argv[0]. */
void shell_run_same(int argc, char **argv);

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
