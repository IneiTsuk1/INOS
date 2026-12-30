/* Processes: fork, the exec family, waiting, exit and the environment. */
#include <stdarg.h>
#include "libc.h"
#include "sys/ptrace.h"
#include "sys/syscall.h"

char **environ;

extern pid_t __libc_pid;                 /* getpid's copy (unistd.c) */

pid_t fork(void) {
    fflush(NULL);                           /* else the child would print it again */
    pid_t pid = (pid_t)__syscall_ret(__syscall0(SYS_FORK));
    if (pid == 0) __libc_pid = 0;           /* the child: a new id, asked for when needed */
    return pid;
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    return (int)__syscall_ret(__syscall3(SYS_EXECVE, (long)path, (long)argv, (long)envp));
}

int execv(const char *path, char *const argv[]) {
    return execve(path, argv, environ);
}

/* A name without '/' is looked for in /bin (inos has no PATH search yet:
   /bin is where every program is). */
int execvp(const char *file, char *const argv[]) {
    if (strchr(file, '/')) return execv(file, argv);
    char path[256];
    if (snprintf(path, sizeof(path), "/bin/%s", file) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return execv(path, argv);
}

#define EXECL_MAX 32

/* Collect execl's arguments into an argv. */
static int gather(const char *arg, va_list list, char *argv[EXECL_MAX + 1]) {
    int n = 0;
    argv[n++] = (char *)arg;
    while (arg != NULL) {
        arg = va_arg(list, const char *);
        if (n == EXECL_MAX) {
            errno = E2BIG;
            return -1;
        }
        argv[n++] = (char *)arg;
    }
    return 0;
}

int execl(const char *path, const char *arg, ...) {
    char *argv[EXECL_MAX + 1];
    va_list list;
    va_start(list, arg);
    int ok = gather(arg, list, argv);
    va_end(list);
    return ok < 0 ? -1 : execv(path, argv);
}

int execlp(const char *file, const char *arg, ...) {
    char *argv[EXECL_MAX + 1];
    va_list list;
    va_start(list, arg);
    int ok = gather(arg, list, argv);
    va_end(list);
    return ok < 0 ? -1 : execvp(file, argv);
}

void _exit(int code) {
    __syscall1(SYS_EXIT, code);
    for (;;) { }                    /* never reached */
}

/* atexit's functions, run last first by exit. */
#define ATEXIT_MAX 32
static void (*at_exit[ATEXIT_MAX])(void);
static int at_exit_count;

int atexit(void (*function)(void)) {
    if (at_exit_count == ATEXIT_MAX) return -1;
    at_exit[at_exit_count++] = function;
    return 0;
}

__attribute__((weak)) void __run_destructors(void);     /* shared libraries' (user/ld) */

void exit(int code) {
    while (at_exit_count > 0) at_exit[--at_exit_count]();
    if (__run_destructors) __run_destructors();
    fflush(NULL);
    _exit(code);
}

void _Exit(int code) {
    _exit(code);
}

int system(const char *command) {
    if (command == NULL) return access("/bin/sh", X_OK) == 0;
    /* While it runs, Ctrl+C is for it, not us; SIGCHLD stays ours to wait. */
    struct sigaction ignore = { SIG_IGN, 0, 0 }, old_int, old_quit;
    sigaction(SIGINT, &ignore, &old_int);
    sigaction(SIGQUIT, &ignore, &old_quit);
    pid_t pid = fork();
    if (pid == 0) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGQUIT, &old_quit, NULL);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    int status = -1;
    if (pid > 0) {
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) {
                status = -1;
                break;
            }
        }
    }
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGQUIT, &old_quit, NULL);
    return status;
}

pid_t waitpid(pid_t pid, int *status, int options) {
    return (pid_t)__syscall_ret(__syscall3(SYS_WAITPID, pid, (long)status, options));
}

pid_t wait(int *status) {
    return waitpid(-1, status, 0);
}

int wait_code(int id, int *code) {
    int status;
    int found = waitpid(id, &status, 0);
    if (found > 0) *code = WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
    return found;
}

int spawn(const struct spawn_request *request) {
    return (int)__syscall_ret(__syscall1(SYS_SPAWN, request));
}

int spawn_simple(const char *path, const char *arguments) {
    struct spawn_request r = { path, arguments, { -1, -1, -1 }, 0 };
    return spawn(&r);
}

/* ---- The environment ---- */

static size_t name_length(const char *entry) {
    size_t n = 0;
    while (entry[n] && entry[n] != '=') n++;
    return n;
}

static char **find(const char *name) {
    size_t n = strlen(name);
    for (char **e = environ; e && *e; e++) {
        if (name_length(*e) == n && strncmp(*e, name, n) == 0) return e;
    }
    return NULL;
}

char *getenv(const char *name) {
    char **e = find(name);
    return e ? *e + strlen(name) + 1 : NULL;
}

/* setenv copies environ to the heap the first time, so it can grow. */
static bool environ_owned;

int setenv(const char *name, const char *value, int overwrite) {
    if (name == NULL || *name == '\0' || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    char **e = find(name);
    if (e && !overwrite) return 0;
    size_t n = strlen(name), v = strlen(value);
    char *entry = malloc(n + v + 2);
    if (entry == NULL) {
        errno = ENOMEM;
        return -1;
    }
    memcpy(entry, name, n);
    entry[n] = '=';
    memcpy(entry + n + 1, value, v + 1);
    if (e) {
        *e = entry;                 /* the old string may be on the stack: not freed */
        return 0;
    }
    size_t count = 0;
    while (environ && environ[count]) count++;
    char **grown = malloc((count + 2) * sizeof(char *));
    if (grown == NULL) {
        free(entry);
        errno = ENOMEM;
        return -1;
    }
    for (size_t i = 0; i < count; i++) grown[i] = environ[i];
    grown[count] = entry;
    grown[count + 1] = NULL;
    if (environ_owned) free(environ);
    environ = grown;
    environ_owned = true;
    return 0;
}

int unsetenv(const char *name) {
    char **e = find(name);
    if (e == NULL) return 0;
    do { e[0] = e[1]; } while (*e++);
    return 0;
}

long ptrace(int request, pid_t id, uint64_t address, uint64_t data, size_t length) {
    return __syscall_ret(__syscall5(SYS_PTRACE, request, id, (long)address, (long)data, (long)length));
}
