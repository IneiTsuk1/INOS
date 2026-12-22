/* login [USER]: ask for a user name (unless given) and the password, then
   become that user and start their shell (item 71). Runs as root: the
   kernel shell, the machine's root console, starts it with `login`.
   Three wrong tries end it. */
#include "libc.h"
#include "account.h"

int main(int argc, char **argv) {
    if (geteuid() != 0) {
        fprintf(stderr, "login: only root can log someone in (try su)\n");
        return 1;
    }
    for (int tries = 0; tries < 3; tries++) {
        char name[64], password[128];
        if (argc > 1 && tries == 0) {
            snprintf(name, sizeof(name), "%s", argv[1]);
        } else if (account_read_line("login: ", name, sizeof(name), false) != 0) {
            return 1;
        }
        if (name[0] == '\0') {
            tries--;
            continue;
        }
        if (account_read_line("Password: ", password, sizeof(password), true) != 0) return 1;
        /* Look the user up after the password, so a wrong name and a wrong
           password look and take the same: a guesser learns neither. */
        bool ok = account_check(name, password);
        memset(password, 0, sizeof(password));
        struct passwd *pw = ok ? getpwnam(name) : NULL;
        if (pw == NULL) {
            fprintf(stderr, "Login incorrect\n");
            continue;
        }
        char shell[128];
        snprintf(shell, sizeof(shell), "%s", pw->pw_shell[0] ? pw->pw_shell : "/bin/sh");
        if (account_become(pw) != 0) {
            fprintf(stderr, "login: cannot become %s: %s\n", name, strerror(errno));
            return 1;
        }
        printf("Welcome, %s.\n", pw->pw_gecos[0] ? pw->pw_gecos : name);
        /* "-sh": a leading '-' tells a shell it is a login shell. */
        const char *base = strrchr(shell, '/') ? strrchr(shell, '/') + 1 : shell;
        char arg0[64];
        snprintf(arg0, sizeof(arg0), "-%s", base);
        char *args[] = { arg0, NULL };
        execv(shell, args);
        fprintf(stderr, "login: cannot run %s: %s\n", shell, strerror(errno));
        return 1;
    }
    fprintf(stderr, "login: too many tries\n");
    return 1;
}
