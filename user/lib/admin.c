#include "admin.h"
#include "dialog.h"
#include "poll.h"

#define WRONG "Authentication failure"  /* what su says (user/su.c) */

static void write_line(int fd, const char *text) {
    write(fd, text, strlen(text));
    write(fd, "\n", 1);
}

/* Run it, through su unless we are root, giving `password` to su and then `line` to
   the command (each may be NULL). The exit
   code, or -1; and what it printed, without su's question. */
static int run(const char *command, const char *password, const char *line, char *said, size_t size) {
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
        if (geteuid() == 0) execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        else execl("/bin/su", "su", "-c", command, (char *)NULL);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    if (pid > 0 && (password || line)) {
        struct sigaction ignore = { .sa_handler = SIG_IGN }, before;
        sigaction(SIGPIPE, &ignore, &before);           /* su may have ended already */
        if (password) write_line(in[1], password);
        if (line) write_line(in[1], line);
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
    const char *question = "Password: ";
    if (password && strncmp(said, question, strlen(question)) == 0) memmove(said, said + strlen(question), strlen(said + strlen(question)) + 1);
    while (said[0] && said[strlen(said) - 1] == '\n') said[strlen(said) - 1] = '\0';
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

enum admin_result admin_run(struct ui *owner, const char *why, const char *command, char *said, size_t size) {
    return admin_run_with(owner, why, command, NULL, said, size);
}

enum admin_result admin_run_with(struct ui *owner, const char *why, const char *command, const char *line,
                                 char *said, size_t size) {
    char password[UI_TEXT_MAX], text[400];
    if (geteuid() == 0) return run(command, NULL, line, said, size) == 0 ? ADMIN_DONE : ADMIN_FAILED;
    for (bool again = false; ; again = true) {
        snprintf(text, sizeof(text), "%s%s Type root's password.", again ? "That was not root's password. " : "", why);
        if (!dialog_password(owner, "Only root may do this", text, password, sizeof(password))) return ADMIN_CANCELLED;
        int code = run(command, password, line, said, size);
        memset(password, 0, sizeof(password));
        if (code == 0) return ADMIN_DONE;
        if (strstr(said, WRONG) == NULL) return ADMIN_FAILED;
    }
}
