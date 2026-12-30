/* /bin/debug, the debugger (docs/debugger.md):
     symbols.c   what is in the program's files: functions, variables and lines
     target.c    the program that is debugged: ptrace, its threads and breakpoints
     steps.c     going on by a line, over a call or to the end of a function
     main.c      the commands */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ptrace.h>
#include <sys/types.h>

/* ---- symbols.c ---- */

struct symbol {
    uint64_t address, size;         /* as the file has it: without where it was loaded */
    const char *name;
    bool function, global;
};

/* From `address` on, up to the next one's, the code is of this line. */
struct line {
    uint64_t address;
    uint32_t file, number;          /* number 0: of no line */
    bool begins;                    /* a good place for a breakpoint */
    bool body;                      /* the function's own work begins here */
    bool end;                       /* no code from here on */
};

/* A file whose code the program runs: itself, or a shared library. */
struct module {
    char path[128];
    uint64_t base;                  /* its addresses are this much higher than in the file */
    uint64_t end;
    void *data;
    size_t size;
    struct symbol *symbols;         /* by address */
    int symbol_count;
    struct line *lines;             /* by address */
    int line_count;
    char **files;
    int file_count;
};

#define MODULES_MAX 16
extern struct module modules[MODULES_MAX];
extern int module_count;

/* Read what the file at `path` says. False (and why, printed) if it cannot. A
   file without lines or symbols is no error. */
bool symbols_load(struct module *m, const char *path);
void modules_forget(void);

struct module *module_at(uint64_t address);
/* What holds `address`, or NULL; and in which module. */
const struct symbol *symbol_at(uint64_t address, struct module **m);
/* A function or variable by name: a global one first. *more: how many others
   have that name. */
const struct symbol *symbol_named(const char *name, struct module **m, int *more);
/* The line of the code at `address`, or NULL. */
const struct line *line_at(uint64_t address, struct module **m);
const char *line_file(const struct module *m, const struct line *l);
/* Where the code of `file`:`number` starts, or of the next line that has any: 0
   if there is none. `file` may leave out directories. */
uint64_t line_address(const char *file, uint32_t number);
/* The first instruction of the function at `address` after it has made its stack
   frame. */
uint64_t function_body(uint64_t address);

/* "add_one+4 (user/x.c:12)" */
const char *describe(uint64_t address);

/* ---- target.c ---- */

extern pid_t target;                /* the program, or 0 */
extern bool target_ours;            /* we started it */
extern pid_t thread;                /* the one that commands are about */
extern struct ptrace_event event;   /* why it is stopped */

bool target_start(char **arguments);
bool target_attach(pid_t pid);
void target_detach(void);
void target_kill(void);

bool regs_read(pid_t of, struct ptrace_regs *r);
bool regs_write(pid_t of, struct ptrace_regs *r);
bool memory_read(uint64_t address, void *out, size_t size);     /* all of it, or false */
bool memory_write(uint64_t address, const void *data, size_t size);

struct breakpoint {
    int number;                     /* 0: this place is free */
    char where[96];                 /* as it was asked for: found again in a new program */
    uint64_t address;               /* 0: not in this program */
    bool once;                      /* tbreak */
    int hits;
};
#define BREAKPOINTS_MAX 64
extern struct breakpoint breakpoints[BREAKPOINTS_MAX];

/* An address from "add_one", "file.c:12" or "*0x1234"; 0, with a message, if
   there is no such place. */
uint64_t place(const char *text, bool quiet);
struct breakpoint *breakpoint_add(const char *where, bool once);
bool breakpoint_delete(int number);

/* Let the program go on until something happens, which is then in `event`. False
   if it has ended (and said so). `signal`: what it gets, or -1 for what
   it was stopped by, if that was meant for it. */
bool target_go(int signal);
/* One instruction of `thread`. */
bool target_step(int signal);
/* Go on until `thread` is at `address` with its stack above `below`. False if
   something else came first. */
bool target_go_to(uint64_t address, uint64_t below);
/* Did what we did last end in one step, with nothing else to tell? */
bool stepped(void);

/* Say why it is stopped, and where. */
void report_stop(void);

/* The callers of `thread`'s code, itself first: how many addresses. */
int stack_trace(uint64_t *out, int max);

extern volatile bool interrupted;   /* Ctrl+C */

/* ---- steps.c ---- */

void step_line(bool into);
void step_instruction(bool into);
void finish(void);
