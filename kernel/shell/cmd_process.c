/* Commands about programs and threads: starting and stopping them, who gets the CPUs, and
   how much they may use. */
#include "shell.h"
#include "cpu.h"
#include "heap.h"
#include "lock.h"
#include "manifest.h"
#include "path.h"
#include "print.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "tsc.h"
#include "user.h"
#include "vars.h"
#include "vfs.h"

#define TOP_MAX 64                  /* programs that top, pstree and killall look at */

static void cmd_ps(int argc, char **argv) {
    (void)argc; (void)argv;
    thread_list();
}

/* The exported variables as "NAME=value" lines, for new programs. The shell
   fills it in before each line's commands start, for they may run at once. */
static char env_text[ENV_MAX];
static size_t env_used;

static void add_exported(const char *name, const char *value, bool exported) {
    size_t n = strlen(name), v = strlen(value);
    if (!exported || env_used + n + v + 3 > sizeof(env_text)) return;
    memcpy(env_text + env_used, name, n);
    env_text[env_used + n] = '=';
    memcpy(env_text + env_used + n + 1, value, v);
    env_used += n + v + 1;
    env_text[env_used++] = '\n';
    env_text[env_used] = '\0';
}

void shell_save_environment(void) {
    env_used = 0;
    env_text[0] = '\0';
    var_each(add_exported);
}

/* A name with no '/' in it, such as "cat", means a program in /bin. */
static bool program_path(const char *name, char *path) {
    bool has_slash = false;
    for (const char *p = name; *p; p++) if (*p == '/') has_slash = true;
    if (has_slash) return shell_path(name, path);
    if (strlen(name) + 6 > PATH_MAX) {
        shell_error("%s: the name is too long\n", name);
        return false;
    }
    memcpy(path, "/bin/", 5);
    memcpy(path + 5, name, strlen(name) + 1);
    return true;
}

/* A program's ends of the pipes, given to it before it first runs. */
struct pipe_ends {
    struct pipe *in, *out;          /* NULL: keep the shell's own */
};

static bool give_pipe_ends(struct thread *t, void *arg) {
    const struct pipe_ends *e = arg;
    if (e->in && !syscall_give_pipe(t, STDIN, e->in, false)) return false;
    if (e->out && !syscall_give_pipe(t, STDOUT, e->out, true)) return false;
    return true;
}

/* Load a program from the disk and run it in user mode. argv[1] is its
   path; the words after it are its arguments. If `wait` is true, wait
   until it ends (Ctrl+C stops it), and add its CPU time to `times` unless
   that is NULL; otherwise it runs in the background. */
static void run_program(int argc, char **argv, bool wait, struct cpu_times *times) {
    if (argc < 2) {
        shell_usage(argv[0]);
        return;
    }
    char path[PATH_MAX];
    if (!program_path(argv[1], path)) return;
    char args[ARGS_MAX];
    shell_join(argc, argv, 2, args, sizeof(args));

    struct vfs_node file;
    struct program_app app;                     /* an app has its limits here too */
    if (!manifest_find_program(path, &file, &app) || file.is_directory) {
        shell_error("No such program: %s\n", path);
        return;
    }
    /* Where its standard input and output go. In a pipeline a program run
       with "run" gets the pipes themselves. Otherwise it prints as the
       shell does, so "> file" catches it; one run with "start" prints on
       the screen and reads nothing. */
    /* If the program crashes, exit() never runs and the code stays 139:
       Unix shells report a crash as 128 + 11, the number of SIGSEGV. */
    int exit_code = 139;
    struct pipe_ends ends = { NULL, NULL };
    struct program_io io = { NULL, NULL, 0, false, env_text, wait ? &exit_code : NULL, NULL, NULL, times };
    if (wait) {
        io.prints_for = thread_current();
        shell_pipes(&ends.in, &ends.out);
        if (ends.in || ends.out) {
            io.setup = give_pipe_ends;
            io.setup_arg = &ends;
        }
        if (ends.in == NULL) io.keyboard = !shell_given_input(&io.input, &io.input_length);
    }
    int id = user_run_program(file.name, &file, &app, args, shell_cwd(), &io);
    if (wait) shell_close_input();               /* only the program reads the pipe now */
    if (id < 0) {
        shell_error("Could not start %s\n", path);
        return;
    }
    if (!wait) {
        kprintf("Started %s as thread %d\n", file.name, id);
        return;
    }
    /* Wait for it without using the CPU, checking for Ctrl+C every 20 ms.
       The program may be reading the keyboard itself, so the shell must
       not take keys: shell_interrupted only looks at a flag. */
    /* Ctrl+C sends SIGINT to it and everything it started: that ends
       them, unless a program has a handler for it. The shell has no other
       way to get control back, so the fourth Ctrl+C sends SIGKILL, which
       no handler can stop. Either way wait until it is gone: on another
       CPU it may still run for a moment (until its next interrupt), and
       it could still write exit_code. */
    int interrupts = 0;
    while (thread_exists(id)) {
        if (shell_interrupted()) {
            interrupts++;
            if (interrupts == 3) kprintf_error("(Ctrl+C once more kills %s)\n", file.name);
            thread_signal_group(id, interrupts < 4 ? SIGINT : SIGKILL);
            shell_drop_keys();                   /* the ^C is in the key buffer too */
        }
        thread_sleep(20);
    }
    if (exit_code != 0) shell_exit_status(exit_code);
}

void shell_run_program(int argc, char **argv) {
    run_program(argc, argv, true, NULL);
}

/* time run PROGRAM [ARGS]: how long it took, and the CPU time it and the
   programs it started used, in user mode and in the kernel. */
static void print_seconds(const char *label, uint64_t tsc) {
    uint64_t us = tsc_to_us(tsc);
    kprintf("%s %lu.%03lus\n", label, us / 1000000, us / 1000 % 1000);
}

static void cmd_time(int argc, char **argv) {
    if (argc < 3 || (strcmp(argv[1], "run") != 0)) {
        shell_usage(argv[0]);
        return;
    }
    struct cpu_times *c = kmalloc(sizeof(*c));
    if (c == NULL) {
        shell_error("time: out of memory\n");
        return;
    }
    memset(c, 0, sizeof(*c));
    c->refs = 1;                                /* ours */
    uint64_t start = tsc_now();
    run_program(argc - 1, argv + 1, true, c);
    uint64_t real = tsc_now() - start;
    uint64_t run = __atomic_load_n(&c->run_tsc, __ATOMIC_ACQUIRE);
    uint64_t sys = __atomic_load_n(&c->sys_tsc, __ATOMIC_ACQUIRE);
    int programs = __atomic_load_n(&c->programs, __ATOMIC_ACQUIRE);
    cpu_times_put(c);
    print_seconds("real", real);
    print_seconds("user", run > sys ? run - sys : 0);
    print_seconds("sys ", sys);
    kprintf("(%d program%s ended)\n", programs, programs == 1 ? "" : "s");
}

static void cmd_run(int argc, char **argv) {
    run_program(argc, argv, true, NULL);
}

/* login [USER]: run /bin/login, which asks for a password and starts the
   user's shell as them (item 71). When it ends, this root console is back. */
static void cmd_login(int argc, char **argv) {
    char *args[3] = { "run", "login", argc > 1 ? argv[1] : NULL };
    if (argc > 2) {
        shell_usage(argv[0]);
        return;
    }
    run_program(argc > 1 ? 3 : 2, args, true, NULL);
}

static void cmd_start(int argc, char **argv) {
    run_program(argc, argv, false, NULL);
}

/* kill ID, or kill -SIGNAL ID: SIGKILL (9) by default, as before. */
static void cmd_kill(int argc, char **argv) {
    uint32_t id, sig = SIGKILL;
    bool numbered = argc == 3 && argv[1][0] == '-' && shell_parse_number(argv[1] + 1, &sig);
    if ((argc != 2 && !numbered) || !shell_parse_number(argv[argc - 1], &id) || sig == 0 || sig >= 32) {
        shell_usage(argv[0]);
        return;
    }
    if (!thread_signal((int)id, (int)sig)) {
        shell_error("kill: no user program is running as thread %u\n", id);
    }
}

/* ulimit [-v KiB|unlimited]: the address-space limit (RLIMIT_AS) of
   programs started from now on. mmap and brk past it fail with ENOMEM. */
static void cmd_ulimit(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "-v") == 0) {
        uint32_t kib;
        if (strcmp(argv[2], "unlimited") == 0) {
            user_set_memory_limit(RLIM_INFINITY);
        } else if (shell_parse_number(argv[2], &kib) && kib > 0) {
            user_set_memory_limit((uint64_t)kib * 1024);
        } else {
            shell_usage(argv[0]);
            return;
        }
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    uint64_t limit = user_memory_limit();
    if (limit == RLIM_INFINITY) kprintf("Programs' memory: unlimited\n");
    else kprintf("Programs' memory: at most %lu KiB of address space each\n", limit / 1024);
}

/* A command that is the program of the same name, /bin/COMMAND. */
void shell_run_same(int argc, char **argv) {
    char *args[8] = { "run" };
    if (argc > 7) {
        shell_usage(argv[0]);
        return;
    }
    for (int i = 0; i < argc; i++) args[i + 1] = argv[i];
    shell_run_program(argc + 1, args);
}

/* service ...: /bin/service, which asks init. */
static void cmd_service(int argc, char **argv) {
    shell_run_same(argc, argv);
}

/* top [SECONDS]: measure for a while (1 second unless told), then list
   every thread by how much CPU it used in that time, busiest first. 100%
   is one whole CPU. CPU time comes from the TSC at every thread switch,
   so it is exact, not a count of timer ticks. */
static void cmd_top(int argc, char **argv) {
    int seconds = 1;
    if (argc > 2 || (argc == 2 && (!shell_parse_int(argv[1], &seconds) || seconds < 1 || seconds > 60))) {
        shell_usage(argv[0]);
        return;
    }
    static struct thread_info before[TOP_MAX], after[TOP_MAX];
    static uint64_t used[TOP_MAX];
    uint64_t idle_before[MAX_CPUS];
    int n_before = thread_snapshot(before, TOP_MAX);
    for (int c = 0; c < cpu_count; c++) idle_before[c] = cpu_idle_tsc(c);
    uint64_t start = tsc_now();
    thread_sleep((uint64_t)seconds * 1000);
    int n = thread_snapshot(after, TOP_MAX);
    uint64_t window = tsc_now() - start;
    if (window == 0) window = 1;

    kprintf("CPU use over %d s (100%% = one CPU):", seconds);
    for (int c = 0; c < cpu_count; c++) {
        uint64_t idle = cpu_idle_tsc(c) - idle_before[c];
        kprintf("  CPU %d %3lu%%", c, idle < window ? 100 - idle * 100 / window : 0);
    }
    kprintf("\n");

    for (int i = 0; i < n; i++) {
        used[i] = after[i].run_tsc;
        for (int j = 0; j < n_before; j++) {
            if (before[j].id == after[i].id) {
                used[i] -= before[j].run_tsc;
                break;
            }
        }
    }
    /* Busiest first: a selection sort of at most TOP_MAX lines. */
    static const char *const states[] = { "ready", "running", "sleeping", "blocked", "dead", "new" };
    kprintf("   ID    CPU  STATE     NICE   TOTAL ms  NAME\n");
    for (int shown = 0; shown < n; shown++) {
        int pick = -1;
        for (int i = 0; i < n; i++) {
            if (used[i] != (uint64_t)-1 && (pick < 0 || used[i] > used[pick])) pick = i;
        }
        struct thread_info *t = &after[pick];
        uint64_t tenths = used[pick] * 1000 / window;
        const char *state = states[t->state];
        kprintf("  %3d  %3lu.%lu%%  %s", t->id, tenths / 10, tenths % 10, state);
        for (size_t pad = strlen(state); pad < 8; pad++) kprintf(" ");     /* no %-8s */
        kprintf("  %4d  %9lu  %s\n", t->nice, tsc_to_us(t->run_tsc) / 1000, t->name);
        used[pick] = (uint64_t)-1;
    }
}

int shell_for_threads(const char *who, bool (*fn)(int id, int arg), int arg) {
    static struct thread_info list[TOP_MAX];
    int number;
    bool by_id = shell_parse_int(who, &number);
    int n = thread_snapshot(list, TOP_MAX), done = 0;
    for (int i = 0; i < n; i++) {
        if (by_id ? list[i].id == number : strcmp(list[i].name, who) == 0) {
            if (fn(list[i].id, arg)) done++;
        }
    }
    return done;
}

/* nice VALUE ID|NAME: from -10 (runs first) to 10 (runs last); 0 is normal. */
static void cmd_nice(int argc, char **argv) {
    int value;
    if (argc != 3 || !shell_parse_int(argv[1], &value) || value < -10 || value > 10) {
        shell_usage(argv[0]);
        return;
    }
    int n = shell_for_threads(argv[2], thread_set_nice, value);
    if (n == 0) shell_error("nice: no thread %s\n", argv[2]);
    else kprintf("%d thread%s now at nice %d\n", n, n == 1 ? "" : "s", value);
}

/* Parse a CPU list such as "1", "0,2" or "0-2" into a mask. */
static bool parse_cpu_list(const char *text, uint64_t *mask) {
    *mask = 0;
    const char *p = text;
    while (*p) {
        int first = 0, last;
        if (*p < '0' || *p > '9') return false;
        while (*p >= '0' && *p <= '9') first = first * 10 + (*p++ - '0');
        last = first;
        if (*p == '-') {
            p++;
            if (*p < '0' || *p > '9') return false;
            last = 0;
            while (*p >= '0' && *p <= '9') last = last * 10 + (*p++ - '0');
        }
        if (first > last || last >= MAX_CPUS) return false;
        for (int c = first; c <= last; c++) *mask |= (uint64_t)1 << c;
        if (*p == ',') p++;
        else if (*p) return false;
    }
    return *mask != 0;
}

static void print_cpu_list(uint64_t mask) {
    bool any = false;
    for (int c = 0; c < MAX_CPUS; c++) {
        if (!((mask >> c) & 1)) continue;
        int last = c;
        while (last + 1 < MAX_CPUS && ((mask >> (last + 1)) & 1)) last++;
        kprintf(any ? ",%d" : "%d", c);
        if (last > c) kprintf("-%d", last);
        any = true;
        c = last;
    }
}

static bool show_affinity(int id, int arg) {
    (void)arg;
    uint64_t mask = thread_get_affinity(id);
    if (mask == 0) return false;
    kprintf("  thread %d may run on CPU%s ", id, (mask & (mask - 1)) ? "s" : "");
    print_cpu_list(mask);
    kprintf("\n");
    return true;
}

static bool set_affinity(int id, int arg) {
    return thread_set_affinity(id, (uint64_t)(uint32_t)arg) == 0;
}

/* taskset ID|NAME: which CPUs a thread may run on.
   taskset CPUS ID|NAME: pin it to CPUS ("1", "0,2", "0-1"). */
static void cmd_taskset(int argc, char **argv) {
    if (argc == 2) {
        if (shell_for_threads(argv[1], show_affinity, 0) == 0) shell_error("taskset: no thread %s\n", argv[1]);
        return;
    }
    uint64_t mask;
    if (argc != 3 || !parse_cpu_list(argv[1], &mask)) {
        shell_usage(argv[0]);
        return;
    }
    if ((mask & cpus_online_mask()) == 0) {
        shell_error("taskset: none of CPUs %s is running\n", argv[1]);
        return;
    }
    int n = shell_for_threads(argv[2], set_affinity, (int)(uint32_t)mask);
    if (n == 0) shell_error("taskset: no thread %s\n", argv[2]);
    else shell_for_threads(argv[2], show_affinity, 0);
}

/* balance [on|off]: the thread balancer, which evens out busy CPUs. */
static void cmd_balance(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        thread_balance_set(argv[1][1] == 'n');
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    uint64_t moved = 0;
    for (int c = 0; c < cpu_count; c++) moved += cpus[c].moved_in;
    kprintf("The thread balancer is %s. Threads moved between CPUs so far: %lu", thread_balance_on() ? "on" : "off", moved);
    kprintf(" (stolen by idle CPUs: ");
    uint64_t stolen = 0;
    for (int c = 0; c < cpu_count; c++) stolen += cpus[c].steals;
    kprintf("%lu)\n", stolen);
}

/* pstree: programs by parent. A program whose parent is the kernel's
   shell (or has ended) is a root; kernel threads are listed after. */
static struct thread_info tree[TOP_MAX];
static int tree_count;

static bool alive(int id) {
    for (int i = 0; i < tree_count; i++) {
        if (tree[i].id == id) return true;
    }
    return false;
}

static void print_branch(int at, int depth) {
    kprintf("  ");
    for (int d = 0; d < depth; d++) kprintf(d == depth - 1 ? "`- " : "   ");
    kprintf("%s (%d", tree[at].name, tree[at].id);
    if (tree[at].group != tree[at].id) kprintf(", group %d", tree[at].group);
    kprintf(")\n");
    if (depth >= 16) return;                    /* deep enough to read */
    for (int i = 0; i < tree_count; i++) {
        if (tree[i].program && tree[i].parent == tree[at].id) print_branch(i, depth + 1);
    }
}

static void cmd_pstree(int argc, char **argv) {
    (void)argv;
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    tree_count = thread_snapshot(tree, TOP_MAX);
    kprintf("Programs:\n");
    int programs = 0;
    for (int i = 0; i < tree_count; i++) {
        if (!tree[i].program) continue;
        programs++;
        if (tree[i].parent == 0 || !alive(tree[i].parent)) print_branch(i, 0);
    }
    if (programs == 0) kprintf("  (none)\n");
    kprintf("Kernel threads:");
    for (int i = 0; i < tree_count; i++) {
        if (!tree[i].program) kprintf(" %s(%d)", tree[i].name, tree[i].id);
    }
    kprintf("\n");
}

static bool kill_one(int id, int arg) {
    (void)arg;
    return thread_kill(id);
}

/* killall NAME: stop every program called NAME. */
static void cmd_killall(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    int n = shell_for_threads(argv[1], kill_one, 0);
    if (n == 0) shell_error("killall: no program called %s\n", argv[1]);
    else kprintf("Stopped %d thread%s\n", n, n == 1 ? "" : "s");
}

const struct command process_commands[] = {
    { "ps",     "ps",                "list the threads",                         NEEDS_NOTHING, cmd_ps },
    { "run",    "run PROGRAM [ARGS]", "run a program and wait (Ctrl+C stops it)", NEEDS_FILES | READS_INPUT,  cmd_run },
    { "time",   "time run PROGRAM [ARGS]", "run a program and show its real, user and kernel time", NEEDS_FILES | READS_INPUT, cmd_time },
    { "login",  "login [USER]",      "log in as a user: their password, then their shell", NEEDS_FILES | READS_INPUT, cmd_login },
    { "start",  "start PROGRAM [ARGS]", "run a program in the background",       NEEDS_FILES,   cmd_start },
    { "kill",   "kill [-SIGNAL] ID", "send a signal (9: stop) to the program running as thread ID", NEEDS_NOTHING, cmd_kill },
    { "ulimit", "ulimit [-v KiB|unlimited]", "limit the memory of programs started from now on", NEEDS_NOTHING, cmd_ulimit },
    { "service", "service [start NAME [ARGUMENT] | stop NAME | restart NAME]", "list the services init runs, or start and stop one", NEEDS_FILES | READS_INPUT, cmd_service },
    { "top",   "top [SECONDS]",    "which threads used the CPUs, over 1 second or SECONDS", NEEDS_NOTHING, cmd_top },
    { "nice",  "nice VALUE ID|NAME", "set a thread's priority: -10 first, 0 normal, 10 last", NEEDS_NOTHING, cmd_nice },
    { "pstree", "pstree",            "programs as a tree, by who started whom", NEEDS_NOTHING, cmd_pstree },
    { "killall", "killall NAME",   "stop every program called NAME",       NEEDS_NOTHING, cmd_killall },
    { "taskset", "taskset [CPUS] ID|NAME", "show or set which CPUs a thread may run on (CPUS: 1, 0,2 or 0-1)", NEEDS_NOTHING, cmd_taskset },
    { "balance", "balance [on|off]", "the thread balancer, which evens out busy CPUs", NEEDS_NOTHING, cmd_balance },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
