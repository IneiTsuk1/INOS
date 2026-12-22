/* su [-c COMMAND] [USER]: run a shell (or one command) as another user,
   root if none is named (item 71). Set-user-id root: it starts as root
   whoever runs it, asks for the other user's password (root is not
   asked), and only then becomes them. */
#include "libc.h"
#include "account.h"

int main(int argc, char **argv) {
    const char *command = NULL;
    int c;
    while ((c = getopt(argc, argv, "c:")) != -1) {
        if (c == 'c') command = optarg;
        else {
            fprintf(stderr, "usage: su [-c COMMAND] [USER]\n");
            return 2;
        }
    }
    const char *name = optind < argc ? argv[optind] : "root";
    if (geteuid() != 0) {
        fprintf(stderr, "su: not set-user-id root (chmod 4755 /bin/su as root)\n");
        return 1;
    }
    struct passwd *pw = getpwnam(name);
    if (pw == NULL) {
        sleep(1);                               /* as slow as a wrong password */
        fprintf(stderr, "su: Authentication failure\n");
        return 1;
    }
    char shell[128];
    snprintf(shell, sizeof(shell), "%s", pw->pw_shell[0] ? pw->pw_shell : "/bin/sh");
    if (getuid() != 0) {                        /* the real user: who ran su */
        char password[128];
        if (account_read_line("Password: ", password, sizeof(password), true) != 0) return 1;
        bool ok = account_check(name, password);
        memset(password, 0, sizeof(password));
        if (!ok) {
            fprintf(stderr, "su: Authentication failure\n");
            return 1;
        }
        pw = getpwnam(name);                    /* account_check reused the buffers */
        if (pw == NULL) return 1;
    }
    if (account_become(pw) != 0) {
        fprintf(stderr, "su: cannot become %s: %s\n", name, strerror(errno));
        return 1;
    }
    if (command) {
        char *args[] = { "sh", "-c", (char *)command, NULL };
        execv("/bin/sh", args);
    } else {
        char *args[] = { "sh", NULL };
        execv(shell, args);
    }
    fprintf(stderr, "su: cannot run a shell: %s\n", strerror(errno));
    return 1;
}
