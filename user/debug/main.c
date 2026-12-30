/* debug: run another program step by step, and look into it (docs/debugger.md).

     debug PROGRAM [ARGUMENTS]      start it
     debug -p ID                    take hold of a program that runs
     debug -c "COMMANDS" ...        do these first, one after the other (between ;)

   The commands are those of gdb, as far as there are any: "help" lists them. */
#include "debug.h"
#include <ctype.h>
#include <errno.h>
#include <lineedit.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static char **start_arguments;      /* for run */
static bool quitting;

/* ---- Numbers and names --------------------------------------------------------- */

static const struct { const char *name; size_t offset; } registers[] = {
#define R(name) { #name, offsetof(struct ptrace_regs, name) }
    R(rax), R(rbx), R(rcx), R(rdx), R(rsi), R(rdi), R(rbp), R(rsp), R(r8), R(r9), R(r10), R(r11),
    R(r12), R(r13), R(r14), R(r15), R(rip), R(rflags),
#undef R
};
#define REGISTERS (sizeof(registers) / sizeof(registers[0]))

static uint64_t *register_named(struct ptrace_regs *r, const char *name) {
    for (size_t i = 0; i < REGISTERS; i++) {
        if (strcmp(registers[i].name, name) == 0) return (uint64_t *)((char *)r + registers[i].offset);
    }
    return NULL;
}

/* A thing to print or change: a register, or a place in memory. */
struct thing {
    bool in_register, is_value;     /* is_value: only a number, such as &x */
    char name[8];                   /* of the register */
    uint64_t address, size, value;
};

/* $rax, a variable, &NAME, *ADDRESS or a number; with +N or -N behind it. */
static bool find_thing(const char *text, struct thing *t) {
    memset(t, 0, sizeof(*t));
    char word[128];
    size_t n = strcspn(text, "+");
    if (n == strlen(text) && n > 1) n = 1 + strcspn(text + 1, "-");
    if (n >= sizeof(word)) n = sizeof(word) - 1;
    memcpy(word, text, n);
    word[n] = '\0';
    int64_t more = text[n] ? strtoll(text + n, NULL, 0) : 0;

    struct ptrace_regs r;
    struct module *m;
    const char *name = word[0] == '&' || word[0] == '*' ? word + 1 : word;
    char *end;
    uint64_t number = strtoull(name, &end, 0);
    if (*name == '$') {
        uint64_t *at = regs_read(thread, &r) ? register_named(&r, name + 1) : NULL;
        if (at == NULL) {
            printf("There is no register \"%s\"\n", name + 1);
            return false;
        }
        t->value = *at + (uint64_t)more;
        t->in_register = word[0] == '$' && more == 0;
        t->is_value = !t->in_register && word[0] != '*';
        snprintf(t->name, sizeof(t->name), "%s", name + 1);
        t->address = t->value;
        t->size = 8;
    } else if (*name && *end == '\0') {
        t->value = t->address = number + (uint64_t)more;
        t->is_value = word[0] != '*';
        t->size = 8;
    } else {
        int others;
        const struct symbol *s = symbol_named(name, &m, &others);
        if (s == NULL) {
            printf("There is nothing named \"%s\"\n", name);
            return false;
        }
        t->value = t->address = m->base + s->address + (uint64_t)more;
        t->is_value = word[0] == '&' || s->function;
        t->size = s->size && more == 0 ? s->size : 8;
        if (word[0] == '*') {                   /* what the pointer in it points to */
            if (!memory_read(t->address, &t->address, 8)) {
                printf("It is not in memory\n");
                return false;
            }
            t->size = 8;
        }
    }
    return true;
}

static void show_memory(uint64_t address, uint64_t size) {
    for (uint64_t at = 0; at < size; at += 16) {
        uint8_t row[16];
        uint64_t n = size - at < 16 ? size - at : 16;
        if (!memory_read(address + at, row, n)) {
            printf("0x%lx is not in its memory\n", address + at);
            return;
        }
        printf("0x%012lx ", address + at);
        for (uint64_t i = 0; i < 16; i++) {
            if (i < n) printf(" %02x", row[i]);
            else printf("   ");
        }
        printf("  ");
        for (uint64_t i = 0; i < n; i++) putchar(isprint(row[i]) ? row[i] : '.');
        putchar('\n');
    }
}

/* ---- Commands ----------------------------------------------------------------- */

static bool have_target(void) {
    if (target == 0) printf("No program is loaded: run starts it\n");
    return target != 0;
}

static void go(int signal) {
    if (target_go(signal)) report_stop();
}

static void do_run(char *arguments) {
    static char *given[64], *text;
    if (start_arguments == NULL && *arguments == '\0') {
        printf("Which program? run PROGRAM ARGUMENTS\n");
        return;
    }
    if (*arguments) {
        /* With a program already named, these are only its arguments. */
        int n = 0;
        char *program = start_arguments ? strdup(start_arguments[0]) : NULL;
        if (program) given[n++] = program;
        text = strdup(arguments);
        for (char *w = text ? strtok(text, " ") : NULL; w && n < 63; w = strtok(NULL, " ")) given[n++] = w;
        given[n] = NULL;
        start_arguments = given;
    }
    if (target) {
        if (!target_ours) {
            printf("detach from %d first\n", target);
            return;
        }
        target_kill();
    }
    if (target_start(start_arguments)) report_stop();
}

static void do_break(char *where) {
    struct breakpoint *b = have_target() ? breakpoint_add(where, false) : NULL;
    if (b) printf("Breakpoint %d at %s\n", b->number, describe(b->address));
}

static void do_tbreak(char *where) {
    struct breakpoint *b = have_target() ? breakpoint_add(where, true) : NULL;
    if (b) printf("Breakpoint %d, for once, at %s\n", b->number, describe(b->address));
}

static void do_delete(char *number) {
    if (*number) {
        if (!breakpoint_delete(atoi(number))) printf("There is no breakpoint %s\n", number);
        return;
    }
    for (int i = 0; i < BREAKPOINTS_MAX; i++) breakpoint_delete(breakpoints[i].number);
}

static void do_continue(char *a)  { (void)a; if (have_target()) go(-1); }
static void do_step(char *a)      { (void)a; if (have_target()) step_line(true); }
static void do_next(char *a)      { (void)a; if (have_target()) step_line(false); }
static void do_stepi(char *a)     { (void)a; if (have_target()) step_instruction(true); }
static void do_nexti(char *a)     { (void)a; if (have_target()) step_instruction(false); }
static void do_finish(char *a)    { (void)a; if (have_target()) finish(); }

static void do_signal(char *number) {
    if (have_target()) go(atoi(number));
}

static void do_backtrace(char *a) {
    (void)a;
    uint64_t callers[64];
    int n = have_target() ? stack_trace(callers, 64) : 0;
    for (int i = 0; i < n; i++) {
        /* A return address is behind its call, perhaps in the next line. */
        const char *text = describe(i ? callers[i] - 1 : callers[i]);
        printf("#%-2d 0x%012lx %s\n", i, callers[i], text);
    }
}

static void do_registers(void) {
    struct ptrace_regs r;
    if (!regs_read(thread, &r)) return;
    for (size_t i = 0; i < REGISTERS; i++) {
        printf("%-6s 0x%016lx%s", registers[i].name, *register_named(&r, registers[i].name), i % 3 == 2 ? "\n" : "   ");
    }
    if (r.call >= 0) printf("It is inside system call %d\n", r.call);
}

static void do_threads(void) {
    pid_t ids[64];
    long n = ptrace(PTRACE_THREADS, target, 0, (uint64_t)(uintptr_t)ids, 64);
    for (long i = 0; i < n && i < 64; i++) {
        struct ptrace_regs r;
        if (!regs_read(ids[i], &r)) continue;
        printf("%c %-5d %s%s\n", ids[i] == thread ? '*' : ' ', ids[i], describe(r.rip),
               r.call >= 0 ? ", in a system call" : "");
    }
}

static void do_info(char *what) {
    if (strncmp(what, "b", 1) == 0) {
        for (int i = 0; i < BREAKPOINTS_MAX; i++) {
            const struct breakpoint *b = &breakpoints[i];
            if (b->number) printf("%-3d %s, hit %d times\n", b->number, b->address ? describe(b->address) : b->where, b->hits);
        }
    } else if (!have_target()) {
        return;
    } else if (strncmp(what, "r", 1) == 0) {
        do_registers();
    } else if (strncmp(what, "t", 1) == 0) {
        do_threads();
    } else if (strncmp(what, "m", 1) == 0) {
        struct ptrace_map m = { .size = sizeof(m) };
        for (uint64_t at = 0; ptrace(PTRACE_MAP, target, at, (uint64_t)(uintptr_t)&m, 0) == 0; at = m.end) {
            printf("%012lx-%012lx %c%c%c %s\n", m.start, m.end, m.prot & PROT_READ ? 'r' : '-',
                   m.prot & PROT_WRITE ? 'w' : '-', m.prot & PROT_EXEC ? 'x' : '-', m.name);
        }
    } else {
        printf("info breakpoints, registers, threads or maps\n");
    }
}

static void do_thread(char *id) {
    if (!have_target()) return;
    struct ptrace_regs r;
    pid_t other = atoi(id);
    if (*id == '\0') {
        do_threads();
    } else if (regs_read(other, &r)) {
        thread = other;
        printf("%d is at %s\n", thread, describe(r.rip));
    } else {
        printf("It has no thread %s\n", id);
    }
}

static void do_print(char *text) {
    struct thing t;
    if (!have_target() || !find_thing(text, &t)) return;
    uint64_t value = t.value;
    if (!t.in_register && !t.is_value) {
        if (t.size != 1 && t.size != 2 && t.size != 4 && t.size != 8) {
            show_memory(t.address, t.size < 256 ? t.size : 256);
            return;
        }
        value = 0;
        if (!memory_read(t.address, &value, t.size)) {
            printf("0x%lx is not in its memory\n", t.address);
            return;
        }
        int shift = (int)(64 - t.size * 8);
        printf("%s = %ld (0x%lx)\n", text, (int64_t)(value << shift) >> shift, value);
        return;
    }
    struct module *m;
    printf("%s = %ld (0x%lx)", text, (long)value, value);
    if (symbol_at(value, &m)) printf(" = %s", describe(value));
    putchar('\n');
}

static void do_set(char *text) {
    char *equals = strchr(text, '=');
    struct thing t, v;
    if (!have_target()) return;
    if (equals == NULL) {
        printf("set PLACE = VALUE\n");
        return;
    }
    char *end = equals;
    while (end > text && end[-1] == ' ') end--;
    *end = '\0';
    equals++;
    while (*equals == ' ') equals++;
    if (!find_thing(text, &t) || !find_thing(equals, &v)) return;
    if (!v.in_register && !v.is_value) {
        v.value = 0;
        if (v.size > 8 || !memory_read(v.address, &v.value, v.size)) return;
    }
    bool ok;
    if (t.in_register) {
        struct ptrace_regs r;
        ok = regs_read(thread, &r);
        if (ok) *register_named(&r, t.name) = v.value;
        ok = ok && regs_write(thread, &r);
    } else {
        ok = !t.is_value && t.size <= 8 && memory_write(t.address, &v.value, t.size);
    }
    if (!ok) printf("That cannot be set%s\n", t.in_register && errno == EBUSY ? " inside a system call" : "");
}

/* x ADDRESS [BYTES] */
static void do_examine(char *text) {
    struct thing t;
    char *size = strchr(text, ' ');
    if (size) *size++ = '\0';
    if (!have_target() || !find_thing(text, &t)) return;
    show_memory(t.address, size ? strtoull(size, NULL, 0) : 64);
}

static void do_string(char *text) {
    struct thing t;
    if (!have_target() || !find_thing(text, &t)) return;
    uint64_t at = t.address;
    if (!t.is_value && !t.in_register && text[0] != '*') {      /* a char * holds where it is */
        if (t.size == 8 && !memory_read(t.address, &at, 8)) return;
    }
    putchar('"');
    char c = 0;
    for (int i = 0; i < 1000 && memory_read(at + (uint64_t)i, &c, 1) && c; i++) putchar(isprint((unsigned char)c) ? c : '.');
    printf("\"\n");
}

static void do_where(char *text) {
    struct thing t;
    if (have_target() && find_thing(text, &t)) printf("%s\n", describe(t.address));
}

static void do_attach(char *id) {
    if (target) printf("%d is loaded: detach from it, or kill it, first\n", target);
    else if (target_attach(atoi(id))) {
        printf("%s (%d) is stopped\n", module_count ? modules[0].path : "The program", target);
        report_stop();
    }
}

static void do_detach(char *a) { (void)a; if (have_target()) target_detach(); }
static void do_kill(char *a)   { (void)a; if (have_target()) target_kill(); }
static void do_quit(char *a)   { (void)a; quitting = true; }
static void do_help(char *a);

/* The first one that a word is the beginning of is meant: so the short names
   work as in gdb. */
static const struct {
    const char *name;
    void (*run)(char *arguments);
    const char *help;
} commands[] = {
    { "break",     do_break,     "break PLACE        stop at a function, FILE:LINE or *ADDRESS" },
    { "backtrace", do_backtrace, "backtrace, bt      who called whom" },
    { "bt",        do_backtrace, NULL },
    { "continue",  do_continue,  "continue           go on" },
    { "next",      do_next,      "next               to the next line, over calls" },
    { "step",      do_step,      "step               to the next line, into calls" },
    { "stepi",     do_stepi,     "stepi, nexti       one instruction, into or over calls" },
    { "si",        do_stepi,     NULL },
    { "nexti",     do_nexti,     NULL },
    { "ni",        do_nexti,     NULL },
    { "finish",    do_finish,    "finish             to the end of this function" },
    { "print",     do_print,     "print WHAT         a variable, $register, &NAME or *ADDRESS" },
    { "set",       do_set,       "set WHAT = VALUE   change it" },
    { "x",         do_examine,   "x WHERE [BYTES]    memory" },
    { "string",    do_string,    "string WHERE       text in memory" },
    { "where",     do_where,     "where ADDRESS      the function and line there" },
    { "info",      do_info,      "info WHAT          breakpoints, registers, threads or maps" },
    { "thread",    do_thread,    "thread ID          look at another thread" },
    { "delete",    do_delete,    "delete [NUMBER]    take away a breakpoint, or all" },
    { "tbreak",    do_tbreak,    "tbreak PLACE       stop there once" },
    { "run",       do_run,       "run [ARGUMENTS]    start it from the beginning" },
    { "signal",    do_signal,    "signal NUMBER      go on with this signal, 0 for none" },
    { "attach",    do_attach,    "attach ID          take hold of a program that runs" },
    { "detach",    do_detach,    "detach             let go of it: it runs on" },
    { "kill",      do_kill,      "kill               end it" },
    { "help",      do_help,      "help               this list" },
    { "quit",      do_quit,      "quit               leave; what debug started ends, others go on" },
};
#define COMMANDS (sizeof(commands) / sizeof(commands[0]))

static void do_help(char *a) {
    (void)a;
    for (size_t i = 0; i < COMMANDS; i++) if (commands[i].help) printf("  %s\n", commands[i].help);
    printf("The first letters are enough, and Enter alone does the last step again.\n");
}

static void obey(char *line) {
    while (*line == ' ' || *line == '\t') line++;
    size_t n = strcspn(line, " \t");
    if (n == 0) return;
    char *arguments = line + n;
    while (*arguments == ' ' || *arguments == '\t') *arguments++ = '\0';
    for (size_t e = strlen(arguments); e > 0 && arguments[e - 1] == ' '; e--) arguments[e - 1] = '\0';
    interrupted = false;
    for (size_t i = 0; i < COMMANDS; i++) {
        if (strncmp(commands[i].name, line, n) == 0) {
            commands[i].run(arguments);
            return;
        }
    }
    printf("There is no command \"%s\": help lists them\n", line);
}

/* ---- Reading them ----------------------------------------------------------------- */

static void complete(const char *word, int word_number, line_add_fn add) {
    size_t n = strlen(word);
    if (word_number == 0) {
        for (size_t i = 0; i < COMMANDS; i++) if (strncmp(commands[i].name, word, n) == 0) add(commands[i].name);
        return;
    }
    for (int i = 0; i < module_count && n > 0; i++) {
        for (int k = 0; k < modules[i].symbol_count; k++) {
            if (strncmp(modules[i].symbols[k].name, word, n) == 0) add(modules[i].symbols[k].name);
        }
    }
}

static bool read_command(char *line, size_t size) {
    fflush(stdout);
    if (line_can_edit()) {
        enum line_result r = line_edit("(debug) ", line, size, complete);
        if (r == LINE_CANCELLED) line[0] = '\0';
        if (r == LINE_OK) line_history_add(line);
        return r != LINE_END;
    }
    if (isatty(0)) {
        printf("(debug) ");
        fflush(stdout);
    }
    interrupted = false;
    if (fgets(line, (int)size, stdin) == NULL) {
        clearerr(stdin);
        line[0] = '\0';
        return interrupted;                     /* Ctrl+C ended the read, not the file */
    }
    line[strcspn(line, "\n")] = '\0';
    return true;
}

static bool repeats(const char *line) {
    static const char *const again[] = { "step", "next", "stepi", "nexti", "continue", "si", "ni" };
    for (size_t i = 0; i < sizeof(again) / sizeof(again[0]); i++) {
        if (*line && strncmp(again[i], line, strlen(line)) == 0) return true;
    }
    return false;
}

static void on_interrupt(int sig) {
    (void)sig;
    interrupted = true;
}

int main(int argc, char **argv) {
    const char *first[32];
    int first_count = 0, id = 0, at = 1;
    for (; at + 1 < argc && argv[at][0] == '-'; at += 2) {
        if (strcmp(argv[at], "-c") == 0 && first_count < 32) first[first_count++] = argv[at + 1];
        else if (strcmp(argv[at], "-p") == 0) id = atoi(argv[at + 1]);
        else break;
    }
    if (at < argc && argv[at][0] == '-') {
        fprintf(stderr, "usage: debug [-c COMMANDS] PROGRAM [ARGUMENTS] | debug [-c COMMANDS] -p ID\n");
        return 2;
    }
    signal(SIGINT, on_interrupt);               /* Ctrl+C and Ctrl+Z are for the program */
    signal(SIGTSTP, on_interrupt);
    if (at < argc) {
        start_arguments = argv + at;
        if (target_start(start_arguments)) report_stop();
        else return 1;
    } else if (id) {
        char text[16];
        snprintf(text, sizeof(text), "%d", id);
        do_attach(text);
        if (target == 0) return 1;
    }
    for (int i = 0; i < first_count && !quitting; i++) {
        char *copy = strdup(first[i]), *rest = NULL;
        for (char *c = copy ? strtok_r(copy, ";", &rest) : NULL; c && !quitting; c = strtok_r(NULL, ";", &rest)) obey(c);
        free(copy);
    }
    char line[512], last[512] = "";
    while (!quitting && read_command(line, sizeof(line))) {
        if (line[0] == '\0' && repeats(last)) strcpy(line, last);
        else snprintf(last, sizeof(last), "%s", line);
        obey(line);
    }
    if (target && target_ours) target_kill();
    else if (target) target_detach();
    return 0;
}
