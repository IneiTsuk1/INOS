#include "admin.h"
#include "dialog.h"
#include "poll.h"

#define WRONG "Authentication failure"  /* what su says (user/commands/su.c) */

static void send(int fd, const char *text) {
    for (size_t left = strlen(text); left > 0; ) {
        ssize_t n = write(fd, text, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;                             /* it has ended: its exit code says more */
        text += n;
        left -= (size_t)n;
    }
}

/* Run it, and give it these two texts to read (or NULL). */
static int run(char *const argv[], const char *first, const char *second, char *said, size_t size) {
    int in[2], out[2], status;
    size_t length = 0;
    said[0] = '\0';
    if (pipe2(in, O_CLOEXEC) < 0) return -1;
    if (pipe2(out, O_CLOEXEC) < 0) {
        close(in[0]);
        close(in[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(out[1], 2);
        execv(argv[0], argv);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    if (pid > 0) {
        struct sigaction ignore = { .sa_handler = SIG_IGN }, before;
        sigaction(SIGPIPE, &ignore, &before);           /* su may have ended already */
        if (first) send(in[1], first);
        if (second) send(in[1], second);
        sigaction(SIGPIPE, &before, NULL);
    }
    close(in[1]);
    while (pid > 0) {
        char rest[128];
        bool room = length + 1 < size;
        ssize_t n = read(out[0], room ? said + length : rest, room ? size - 1 - length : sizeof(rest));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (room) length += (size_t)n;
    }
    said[length] = '\0';
    close(out[0]);
    if (pid < 0) return -1;
    while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return -1;
    while (length > 0 && said[length - 1] == '\n') said[--length] = '\0';
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int admin_program(char *const argv[], const char *input, char *said, size_t size) {
    return run(argv, input, NULL, said, size);
}

enum admin_result admin_run(struct ui *owner, const char *why, const char *command, char *said, size_t size) {
    return admin_run_with(owner, why, command, NULL, said, size);
}

enum admin_result admin_run_with(struct ui *owner, const char *why, const char *command, const char *input,
                                 char *said, size_t size) {
    static const char question[] = "Password: ";        /* su's */
    char password[UI_TEXT_MAX + 1], text[400];
    char *const as_root[] = { "/bin/sh", "-c", (char *)command, NULL };
    char *const with_su[] = { "/bin/su", "-c", (char *)command, NULL };
    if (geteuid() == 0) return run(as_root, input, NULL, said, size) == 0 ? ADMIN_DONE : ADMIN_FAILED;
    for (bool again = false; ; again = true) {
        snprintf(text, sizeof(text), "%s%s Type root's password.", again ? "That was not root's password. " : "", why);
        if (!dialog_password(owner, "Only root may do this", text, password, UI_TEXT_MAX)) return ADMIN_CANCELLED;
        strcat(password, "\n");
        int code = run(with_su, password, input, said, size);
        memset(password, 0, sizeof(password));
        size_t n = strlen(question);
        if (strncmp(said, question, n) == 0) memmove(said, said + n, strlen(said + n) + 1);
        if (code == 0) return ADMIN_DONE;
        if (strstr(said, WRONG) == NULL) return ADMIN_FAILED;
    }
}
