/* The program that is debugged: starting it and taking hold of it, its
   breakpoints, and what it stopped for. */
#include "debug.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

pid_t target;
bool target_ours;
pid_t thread;
struct ptrace_event event;
struct breakpoint breakpoints[BREAKPOINTS_MAX];
volatile bool interrupted;

/* Threads that stopped at a breakpoint, and have not run its instruction yet:
   when they go on, they must not stop at it once more. */
#define WAITING_MAX 64
static struct { pid_t thread; uint64_t address; } waiting[WAITING_MAX];
static int waiting_count;

static uint64_t number_of(const void *p) {
    return (uint64_t)(uintptr_t)p;
}

/* ---- The terminal --------------------------------------------------------------- */

/* The program and we use the same one. While it runs, it has the terminal as
   it left it; while it is stopped, we have it as it was at first. */
static struct termios our_settings, its_settings;
static pid_t its_group;
static bool on_terminal;

static void terminal_ours(void) {
    if (!on_terminal) return;
    its_group = tcgetpgrp(0);
    tcgetattr(0, &its_settings);
    if (its_group > 0 && its_group != getpgrp()) {
        signal(SIGTTOU, SIG_IGN);               /* we may be in the background now */
        tcsetpgrp(0, getpgrp());
        signal(SIGTTOU, SIG_DFL);
    }
    tcsetattr(0, TCSANOW, &our_settings);
}

static void terminal_its(void) {
    if (!on_terminal) return;
    tcsetattr(0, TCSANOW, &its_settings);
    if (its_group > 0 && its_group != getpgrp()) tcsetpgrp(0, its_group);
}

/* ---- Registers and memory --------------------------------------------------------- */

bool regs_read(pid_t of, struct ptrace_regs *r) {
    r->size = sizeof(*r);
    return ptrace(PTRACE_GETREGS, of, 0, number_of(r), 0) == 0;
}

bool regs_write(pid_t of, struct ptrace_regs *r) {
    r->size = sizeof(*r);
    return ptrace(PTRACE_SETREGS, of, 0, number_of(r), 0) == 0;
}

bool memory_read(uint64_t address, void *out, size_t size) {
    return ptrace(PTRACE_READ, target, address, number_of(out), size) == (long)size;
}

bool memory_write(uint64_t address, const void *data, size_t size) {
    return ptrace(PTRACE_WRITE, target, address, number_of(data), size) == (long)size;
}

/* ---- Its files -------------------------------------------------------------------- */

/* Shared libraries have only a name in the memory map: they are in /lib. */
static const char *file_of(const char *name, char *path, size_t size) {
    if (name[0] == '/') return name;
    snprintf(path, size, "/lib/%s", name);
    return access(path, R_OK) == 0 ? path : NULL;
}

#define FILES_MAX (2 * MODULES_MAX)

/* Which files does the program run now, and where are they? True if that changed. */
static bool find_modules(void) {
    struct { char path[128]; uint64_t start, end; bool code; } found[FILES_MAX];
    int count = 0;
    struct ptrace_map map = { .size = sizeof(map) };
    for (uint64_t at = 0; ptrace(PTRACE_MAP, target, at, number_of(&map), 0) == 0; at = map.end) {
        if (map.name[0] == '\0' || map.name[0] == '[') continue;
        char made[160];
        const char *path = file_of(map.name, made, sizeof(made));
        if (path == NULL) continue;
        int i = 0;
        while (i < count && strcmp(found[i].path, path) != 0) i++;
        if (i == count) {
            if (count == FILES_MAX) continue;
            snprintf(found[count].path, sizeof(found[count].path), "%s", path);
            found[count].code = false;
            found[count++].start = map.start;
        }
        found[i].end = map.end;
        if (map.prot & PROT_EXEC) found[i].code = true;
    }
    /* Data files are mapped too: only what has code in it counts. */
    int files = count;
    count = 0;
    for (int i = 0; i < files; i++) if (found[i].code && count < MODULES_MAX) found[count++] = found[i];
    bool same = count == module_count;
    for (int i = 0; i < count && same; i++) {
        same = strcmp(modules[i].path, found[i].path) == 0 && modules[i].base == found[i].start;
    }
    if (same) return false;
    modules_forget();
    for (int i = 0; i < count; i++) {
        symbols_load(&modules[i], found[i].path);        /* one that it cannot read has no symbols */
        modules[i].base = found[i].start;               /* linked at 0 */
        modules[i].end = found[i].end;
        module_count++;
    }
    return true;
}

/* ---- Breakpoints -------------------------------------------------------------------- */

uint64_t place(const char *text, bool quiet) {
    char file[96];
    const char *colon = strrchr(text, ':');
    if (*text == '*') {
        char *end;
        uint64_t address = strtoull(text + 1, &end, 0);
        if (end != text + 1 && *end == '\0') return address;
        if (!quiet) printf("\"%s\" is not an address\n", text + 1);
        return 0;
    }
    if (colon && (size_t)(colon - text) < sizeof(file)) {
        snprintf(file, sizeof(file), "%.*s", (int)(colon - text), text);
        uint64_t address = line_address(file, (uint32_t)strtoul(colon + 1, NULL, 10));
        if (address == 0 && !quiet) printf("There is no code at %s\n", text);
        return address;
    }
    struct module *m;
    int more;
    const struct symbol *s = symbol_named(text, &m, &more);
    if (s == NULL || !s->function) {
        if (!quiet) printf("There is no function \"%s\"\n", text);
        return 0;
    }
    if (more && !quiet) printf("%d others have the name %s: FILE:LINE names one of them\n", more, text);
    return function_body(m->base + s->address);
}

/* Is another one at this address already? The kernel has it once. */
static bool taken(uint64_t address, const struct breakpoint *but) {
    for (int i = 0; i < BREAKPOINTS_MAX; i++) {
        if (&breakpoints[i] != but && breakpoints[i].number && breakpoints[i].address == address) return true;
    }
    return false;
}

static bool insert(struct breakpoint *b) {
    if (b->address == 0) return false;
    if (taken(b->address, b) || ptrace(PTRACE_BREAK, target, b->address, 0, 0) == 0 || errno == EEXIST) return true;
    b->address = 0;
    return false;
}

struct breakpoint *breakpoint_add(const char *where, bool once) {
    static int last;
    uint64_t address = place(where, false);
    if (address == 0) return NULL;
    for (int i = 0; i < BREAKPOINTS_MAX; i++) {
        struct breakpoint *b = &breakpoints[i];
        if (b->number) continue;
        *b = (struct breakpoint){ .number = last + 1, .address = address, .once = once };
        snprintf(b->where, sizeof(b->where), "%s", where);
        if (!insert(b)) {
            printf("There can be no breakpoint at 0x%lx: %s\n", address, strerror(errno));
            b->number = 0;
            return NULL;
        }
        last++;
        return b;
    }
    printf("No more than %d breakpoints\n", BREAKPOINTS_MAX);
    return NULL;
}

bool breakpoint_delete(int number) {
    for (int i = 0; i < BREAKPOINTS_MAX; i++) {
        struct breakpoint *b = &breakpoints[i];
        if (b->number != number || number == 0) continue;
        if (target && b->address && !taken(b->address, b)) ptrace(PTRACE_UNBREAK, target, b->address, 0, 0);
        b->number = 0;
        return true;
    }
    return false;
}

/* The files changed: look for the places again. `all`: it is another program, and
   the kernel has none of them any more. */
static void place_again(bool all) {
    for (int i = 0; i < BREAKPOINTS_MAX; i++) {
        struct breakpoint *b = &breakpoints[i];
        if (b->number == 0 || (!all && b->address) || b->where[0] == '*') continue;
        b->address = 0;
        b->address = place(b->where, true);
        insert(b);
    }
}

/* ---- What happens to it ---------------------------------------------------------------- */

/* Wait for the next event. False if the program has ended. */
static bool wait_event(void) {
    int status;
    while (waitpid(target, &status, 0) < 0) {
        if (errno != EINTR) {
            printf("The program is gone: %s\n", strerror(errno));
            target = 0;
            break;
        }
        /* Ctrl+C reaches what we started as well, as a signal. Others are not
           in the foreground. */
        if (interrupted && !target_ours) ptrace(PTRACE_INTERRUPT, target, 0, 0, 0);
        interrupted = false;
    }
    terminal_ours();
    if (target && WIFSTOPPED(status)) {
        event = (struct ptrace_event){ .size = sizeof(event) };
        if (ptrace(PTRACE_EVENT, target, 0, number_of(&event), 0) == 0) {
            thread = event.thread;
            if (event.kind == PTRACE_EVENT_EXEC) {
                waiting_count = 0;
                modules_forget();
            }
            if (find_modules()) place_again(event.kind == PTRACE_EVENT_EXEC);
            if (event.kind == PTRACE_EVENT_BREAK && waiting_count < WAITING_MAX) {
                waiting[waiting_count].thread = event.thread;
                waiting[waiting_count++].address = event.address;
            }
            return true;
        }
        if (waitpid(target, &status, 0) < 0) status = 0;        /* killed since */
    }
    if (target && WIFSIGNALED(status)) {
        printf("The program was ended by signal %d, %s\n", WTERMSIG(status), strsignal(WTERMSIG(status)));
    } else if (target) {
        printf("The program has ended with %d\n", WEXITSTATUS(status));
    }
    target = 0;
    waiting_count = 0;
    return false;
}

/* Is this signal only a way to stop it for us? */
static bool is_for_us(int signal) {
    return signal == SIGINT || signal == SIGTRAP || signal == SIGSTOP || signal == SIGTSTP || signal == SIGTTIN ||
           signal == SIGTTOU;
}

static int signal_to_give(int signal) {
    if (signal >= 0) return signal;
    return event.kind == PTRACE_EVENT_SIGNAL && !is_for_us(event.signal) ? event.signal : 0;
}

/* Signals that programs expect all the time: give them on without a word. */
static bool is_dull(void) {
    return event.kind == PTRACE_EVENT_SIGNAL && (event.signal == SIGCHLD || event.signal == SIGALRM ||
                                                 event.signal == SIGWINCH || event.signal == SIGURG);
}

bool stepped(void) {
    return event.kind == PTRACE_EVENT_STEP;
}

static void forget_waiting(int i) {
    waiting[i] = waiting[--waiting_count];
}

static bool step_once(pid_t which, int signal) {
    for (int i = waiting_count - 1; i >= 0; i--) if (waiting[i].thread == which) forget_waiting(i);
    terminal_its();
    if (ptrace(PTRACE_SINGLESTEP, which, 0, (uint64_t)signal, 0) < 0) {
        terminal_ours();
        if (errno == ESRCH) return wait_event();        /* it was killed */
        printf("It cannot make a step: %s\n", strerror(errno));
        event.kind = PTRACE_EVENT_STOP;
        return true;
    }
    return wait_event();
}

bool target_step(int signal) {
    pid_t which = thread;
    signal = signal_to_give(signal);
    do {
        if (!step_once(which, signal)) return false;
        signal = signal_to_give(-1);
    } while (is_dull());
    return true;
}

bool target_go(int signal) {
    signal = signal_to_give(signal);
    do {
        /* Each thread at a breakpoint that we know of: past it first. */
        while (waiting_count > 0) {
            struct ptrace_regs r;
            pid_t which = waiting[0].thread;
            if (!regs_read(which, &r) || r.rip != waiting[0].address) {
                forget_waiting(0);              /* it ended, or somebody moved it */
                continue;
            }
            if (!step_once(which, signal)) return false;
            signal = 0;
            if (!stepped() && !is_dull()) return true;
            if (is_dull()) signal = event.signal;
        }
        terminal_its();
        if (ptrace(PTRACE_CONT, target, 0, (uint64_t)signal, 0) < 0 && errno != ESRCH) {
            terminal_ours();
            printf("It cannot go on: %s\n", strerror(errno));
            event.kind = PTRACE_EVENT_STOP;
            return true;
        }
        if (!wait_event()) return false;
        signal = signal_to_give(-1);
    } while (is_dull());
    return true;
}

bool target_go_to(uint64_t address, uint64_t below) {
    pid_t which = thread;
    bool mine = !taken(address, NULL);
    if (mine && ptrace(PTRACE_BREAK, target, address, 0, 0) < 0) {
        printf("It cannot be stopped at 0x%lx: %s\n", address, strerror(errno));
        event.kind = PTRACE_EVENT_STOP;
        return false;
    }
    bool there = false;
    for (;;) {
        struct ptrace_regs r;
        if (!target_go(-1)) return false;
        if (event.kind != PTRACE_EVENT_BREAK || event.address != address) break;
        /* Another thread, or a call of the same function from within it, comes
           by here first. */
        there = event.thread == which && regs_read(which, &r) && r.rsp > below;
        if (there || !mine) break;
    }
    if (mine) ptrace(PTRACE_UNBREAK, target, address, 0, 0);
    return there;
}

/* ---- Taking hold of it and letting go ------------------------------------------------- */

static void take_terminal_settings(void) {
    on_terminal = isatty(0) && tcgetattr(0, &our_settings) == 0;
    its_settings = our_settings;
    its_group = getpgrp();
}

bool target_start(char **arguments) {
    take_terminal_settings();
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        if (ptrace(PTRACE_TRACEME, 0, 0, 0, 0) == 0) execvp(arguments[0], arguments);
        fprintf(stderr, "debug: %s: %s\n", arguments[0], strerror(errno));
        _exit(127);
    }
    if (pid < 0) {
        printf("It cannot be started: %s\n", strerror(errno));
        return false;
    }
    target = pid;
    target_ours = true;
    return wait_event();
}

bool target_attach(pid_t pid) {
    take_terminal_settings();
    on_terminal = false;                        /* it has its own, if any */
    if (ptrace(PTRACE_ATTACH, pid, 0, 0, 0) < 0) {
        printf("There is no hold of %d: %s\n", pid, strerror(errno));
        return false;
    }
    target = pid;
    target_ours = false;
    modules_forget();
    waiting_count = 0;
    if (!wait_event()) return false;
    place_again(true);
    return true;
}

void target_detach(void) {
    if (ptrace(PTRACE_DETACH, target, 0, (uint64_t)signal_to_give(-1), 0) < 0) {
        printf("It is not let go of: %s\n", strerror(errno));
        return;
    }
    printf("%d goes on without us\n", target);
    target = 0;
    waiting_count = 0;
}

void target_kill(void) {
    kill(target, SIGKILL);
    while (waitpid(target, NULL, 0) < 0 && errno == EINTR) { }
    target = 0;
    waiting_count = 0;
}

/* ---- Where it is ------------------------------------------------------------------------ */

int stack_trace(uint64_t *out, int max) {
    struct ptrace_regs r;
    if (max < 1 || !regs_read(thread, &r)) return 0;
    int n = 0;
    out[n++] = r.rip;
    uint64_t frame = r.rbp, pair[2];
    /* The first two instructions of a function make its frame: before that, the
       return address is still on top of the stack, or just below the old frame. */
    struct module *m;
    const struct symbol *s = symbol_at(r.rip, &m);
    if (s && s->function && r.rip - m->base - s->address <= 1 && n < max) {
        uint64_t at = r.rsp + (r.rip - m->base - s->address) * 8;
        if (memory_read(at, pair, 8) && module_at(pair[0])) out[n++] = pair[0];
    }
    uint64_t above = r.rsp;
    while (n < max && frame >= above && frame % 8 == 0 && memory_read(frame, pair, sizeof(pair)) && pair[1]) {
        out[n++] = pair[1];
        above = frame + 1;
        frame = pair[0];
    }
    return n;
}

/* The line itself, if its file is at hand. */
static void show_source(uint64_t address) {
    struct module *m;
    const struct line *l = line_at(address, &m);
    FILE *f = l ? fopen(line_file(m, l), "r") : NULL;
    if (f == NULL) return;
    char text[256];
    uint32_t n = 0;
    while (n < l->number && fgets(text, sizeof(text), f)) if (strchr(text, '\n')) n++;
    if (n == l->number) printf("%u\t%s", l->number, text);
    fclose(f);
}

void report_stop(void) {
    struct ptrace_regs r;
    if (target == 0 || !regs_read(thread, &r)) return;
    char who[32] = "";
    if (ptrace(PTRACE_THREADS, target, 0, 0, 0) > 1) snprintf(who, sizeof(who), "Thread %d: ", thread);
    fputs(who, stdout);
    switch (event.kind) {
    case PTRACE_EVENT_BREAK:
        for (int i = 0; i < BREAKPOINTS_MAX; i++) {
            struct breakpoint *b = &breakpoints[i];
            if (b->number == 0 || b->address != event.address) continue;
            b->hits++;
            printf("Breakpoint %d, ", b->number);
            if (b->once) breakpoint_delete(b->number);
        }
        break;
    case PTRACE_EVENT_SIGNAL:
        printf("Signal %d, %s", event.signal, strsignal(event.signal));
        if (event.signal == SIGSEGV) printf(", for address 0x%lx", event.address);
        printf("\n");
        break;
    case PTRACE_EVENT_EXEC:
        printf("%s (%d) is loaded, and stopped before its first instruction\n",
               module_count ? modules[0].path : "The program", target);
        break;
    }
    printf("%s\n", describe(r.rip));
    show_source(r.rip);
}
