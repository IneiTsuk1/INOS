/* kill [-SIGNAL] ID...: send a signal (TERM if none is named) to
   programs. SIGNAL is a number or a name: -9, -KILL, -SIGINT. -l lists
   the names. */
#include "libc.h"

static const char *const names[] = {
    [SIGHUP] = "HUP", [SIGINT] = "INT", [SIGQUIT] = "QUIT", [SIGILL] = "ILL", [SIGTRAP] = "TRAP",
    [SIGABRT] = "ABRT", [SIGBUS] = "BUS", [SIGFPE] = "FPE", [SIGKILL] = "KILL", [SIGUSR1] = "USR1",
    [SIGSEGV] = "SEGV", [SIGUSR2] = "USR2", [SIGPIPE] = "PIPE", [SIGALRM] = "ALRM", [SIGTERM] = "TERM",
    [SIGCHLD] = "CHLD", [SIGCONT] = "CONT", [SIGSTOP] = "STOP", [SIGTSTP] = "TSTP",
};
#define NAMES ((int)(sizeof(names) / sizeof(names[0])))

static int signal_number(const char *text) {
    if (isdigit((unsigned char)*text)) return atoi(text);
    if (strncmp(text, "SIG", 3) == 0) text += 3;
    for (int i = 1; i < NAMES; i++) if (names[i] && strcmp(names[i], text) == 0) return i;
    return -1;
}

int main(int argc, char **argv) {
    int sig = SIGTERM, i = 1;
    if (argc > 1 && strcmp(argv[1], "-l") == 0) {
        for (int s = 1; s < NAMES; s++) if (names[s]) printf("%2d %s\n", s, names[s]);
        return 0;
    }
    if (argc > 1 && argv[1][0] == '-') {
        sig = signal_number(argv[1] + 1);
        if (sig < 0) {
            fprintf(stderr, "kill: no signal called %s\n", argv[1] + 1);
            return 2;
        }
        i++;
    }
    if (i == argc) {
        fprintf(stderr, "Usage: kill [-SIGNAL] ID...\n");
        return 2;
    }
    int result = 0;
    for (; i < argc; i++) {
        if (kill(atoi(argv[i]), sig) < 0) {
            fprintf(stderr, "kill: %s: %s\n", argv[i], strerror(errno));
            result = 1;
        }
    }
    return result;
}
