/* session [USER]: the session manager, a service of init. It shows the
   login screen, runs the desktop of whoever logs in, as them, and shows
   the login screen again when they log out. With USER it starts as that
   user, without a password (the kernel's shell does so: it is the machine's
   root console). So it does once at boot if /etc/autologin names a user.

   It keeps the display and the name /display itself, and lends both to each
   display server it starts, with a pipe to ask for sleep. So a display server needs no rights of its own,
   the text console does not show between two of them, and no other program
   can take the name. */
#include "libc.h"
#include "account.h"
#include "display_protocol.h"
#include "poll.h"
#include "service.h"
#include "session.h"

#define AUTOLOGIN_FILE "/etc/autologin"
#define TAKE_MS        10000        /* wait this long for whoever has the display */
#define CRASH_MS       60000        /* this many crashes this close together, and it is hopeless */
#define CRASHES        3
#define DESKTOP_NICE   (-5)         /* every program waits for it, so it goes before them */
#define LENT_DISPLAY   3            /* the desktop's descriptors for them */
#define LENT_LISTENER  4

static int display = -1, listener = -1;
static int wake[2];                 /* a pipe: signal handlers end poll with it */
static int sleepy[2];               /* a pipe: the desktop asks for sleep with it */
static volatile sig_atomic_t told_to_end;
static pid_t init;

static void on_signal(int sig) {
    int error = errno;
    if (sig == SIGTERM) told_to_end = 1;
    write(wake[1], "", 1);
    errno = error;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* If init dies, nobody could stop us any more: end too. */
static bool must_end(void) {
    return told_to_end || getppid() != init;
}

static void wait_a_moment(void) {
    struct pollfd p[2] = { { .fd = wake[0], .events = POLLIN }, { .fd = sleepy[0], .events = POLLIN } };
    char bytes[64];
    if (poll(p, 2, 1000) <= 0) return;
    while (read(wake[0], bytes, sizeof(bytes)) > 0) { }
    bool asked = false;
    while (read(sleepy[0], bytes, sizeof(bytes)) > 0) asked = true;     /* twice is once */
    if (asked && !must_end() && init_request(INIT_SLEEP, "", "", NULL) < 0) {
        fprintf(stderr, "session: cannot ask init to let the machine sleep: %s\n", strerror(errno));
    }
}

/* The one before us may still be ending, so try for a while. */
static bool take_display(void) {
    struct display_info info;
    for (int64_t give_up = now_ms() + TAKE_MS; !must_end(); usleep(50000)) {
        if (display < 0) display = display_open(&info);
        if (display >= 0 && listener < 0) listener = channel_listen(DISPLAY_CHANNEL);
        if (listener >= 0) return true;
        bool busy = errno == EBUSY || errno == EADDRINUSE;
        if (!busy || now_ms() > give_up) break;
    }
    if (!must_end()) fprintf(stderr, "session: cannot take the screen: %s\n", strerror(errno));
    return false;
}

/* ---- Running the two programs -------------------------------------------------------- */

/* A display server, as `who`. For the login screen, or for their desktop. */
static pid_t start_desktop(const struct passwd *who, bool login, bool restarted) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    setsid();
    signal(SIGPIPE, SIG_DFL);
    /* Out of the way first: ours may have the numbers it is to get. */
    int d = fcntl(display, F_DUPFD, 10), l = fcntl(listener, F_DUPFD, 10), s = fcntl(sleepy[1], F_DUPFD, 10);
    if (d < 0 || l < 0 || s < 0 || dup2(d, LENT_DISPLAY) < 0 || dup2(l, LENT_LISTENER) < 0 ||
        dup2(s, SESSION_SLEEP_FD) < 0) _exit(1);
    close(d);
    close(l);
    close(s);
    /* While we are root: a user may not. The programs that it starts get 0 again (spawn). */
    if (setpriority(PRIO_PROCESS, 0, DESKTOP_NICE) < 0) {
        fprintf(stderr, "session: the desktop's priority: %s\n", strerror(errno));
    }
    if (account_become(who) < 0) {
        fprintf(stderr, "session: cannot become %s: %s\n", who->pw_name, strerror(errno));
        _exit(1);
    }
    execl("/bin/desktop", "desktop", "-s", login ? "login" : restarted ? "restarted" : "user", NULL);
    fprintf(stderr, "session: /bin/desktop: %s\n", strerror(errno));
    _exit(1);
}

/* The login screen's window. It writes the user's name to *names. */
static pid_t start_greeter(int *names) {
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        signal(SIGPIPE, SIG_DFL);
        dup2(ends[1], 1);
        execl("/bin/greeter", "greeter", NULL);
        fprintf(stderr, "session: /bin/greeter: %s\n", strerror(errno));
        _exit(1);
    }
    close(ends[1]);
    if (pid > 0) *names = ends[0];
    else close(ends[0]);
    return pid;
}

static void end_and_wait(pid_t pid) {
    int status;
    kill(pid, SIGTERM);
    for (int64_t give_up = now_ms() + 5000; waitpid(pid, &status, WNOHANG) == 0; wait_a_moment()) {
        if (now_ms() > give_up) kill(pid, SIGKILL);
    }
}

/* What the user chose, or -1 for a crash. */
static int choice(int status) {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return code == SESSION_DONE || (code >= SESSION_RESTART && code <= SESSION_TEXT_CONSOLE) ? code : -1;
}

/* When the last crashes were: one of these for each login screen, and for
   each user's desktop. */
struct crash_log {
    int64_t when[CRASHES];
    int next;
};

/* Say that `what` crashed. True if it did so CRASHES times in CRASH_MS. */
static bool crashed(struct crash_log *log, const char *what, int status) {
    if (WIFSIGNALED(status)) fprintf(stderr, "session: %s crashed (%s)\n", what, strsignal(WTERMSIG(status)));
    else fprintf(stderr, "session: %s ended (exit code %d)\n", what, WEXITSTATUS(status));
    log->when[log->next] = now_ms();
    log->next = (log->next + 1) % CRASHES;
    int64_t oldest = log->when[log->next];                  /* 0: there were not that many */
    return oldest != 0 && now_ms() - oldest < CRASH_MS;
}

/* The login screen, until someone may log in: SESSION_DONE and their name.
   -1 if it keeps crashing, or we must end. */
static int log_in(char *name, size_t size) {
    struct crash_log log = { 0 };
    struct passwd *nobody = getpwnam("nobody");             /* its server needs no rights at all */
    if (nobody == NULL) {
        fprintf(stderr, "session: there is no user nobody\n");
        return -1;
    }
    while (!must_end()) {
        int status = 0, names = -1, result = -1;
        pid_t server = start_desktop(nobody, true, false);
        pid_t greeter = server > 0 ? start_greeter(&names) : -1;
        const char *what = "the login screen";
        bool server_ended = false;
        while (greeter > 0 && !must_end()) {
            if (waitpid(greeter, &status, WNOHANG) == greeter) {
                greeter = 0;
                result = choice(status);
                break;
            }
            if (waitpid(server, &status, WNOHANG) == server) {
                server_ended = true;
                what = "the login screen's desktop";
                break;
            }
            wait_a_moment();
        }
        if (greeter > 0) end_and_wait(greeter);
        if (result == SESSION_DONE) {
            ssize_t n = read(names, name, size - 1);
            name[n > 0 ? n : 0] = '\0';
            if (n <= 0) result = -1;
        }
        if (names >= 0) close(names);
        if (server > 0 && !server_ended) end_and_wait(server);
        if (result >= 0) return result;
        if (server <= 0 || greeter < 0) {
            fprintf(stderr, "session: cannot start the login screen: %s\n", strerror(errno));
            return -1;
        }
        if (!must_end() && crashed(&log, what, status)) return -1;
    }
    return -1;
}

/* A user's desktop, until they log out. If it crashes it starts again. */
static int run_desktop(const char *name) {
    struct crash_log log = { 0 };
    bool restarted = false;
    while (!must_end()) {
        int status = 0;
        struct passwd *user = getpwnam(name);
        if (user == NULL) {
            fprintf(stderr, "session: there is no user %s\n", name);
            return SESSION_DONE;
        }
        bool root = user->pw_uid == 0;
        pid_t pid = start_desktop(user, false, restarted);
        if (pid < 0) {
            fprintf(stderr, "session: cannot start the desktop: %s\n", strerror(errno));
            return SESSION_DONE;
        }
        while (waitpid(pid, &status, WNOHANG) == 0) {
            if (must_end()) {
                end_and_wait(pid);
                return SESSION_DONE;
            }
            wait_a_moment();
        }
        int result = choice(status);
        /* The text console is root's: another user's desktop cannot give it. */
        if (result == SESSION_TEXT_CONSOLE && !root) return SESSION_DONE;
        if (result >= 0) return result;
        if (crashed(&log, "the desktop", status)) return SESSION_DONE;
        restarted = true;
    }
    return SESSION_DONE;
}

/* The first line of /etc/autologin, once each boot. */
static bool autologin(char *name, size_t size) {
    int once = open("/tmp/.autologin", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (once < 0) return false;
    close(once);
    FILE *f = fopen(AUTOLOGIN_FILE, "re");
    if (f == NULL) return false;
    bool ok = fgets(name, (int)size, f) != NULL;
    fclose(f);
    name[ok ? strcspn(name, " \t\n") : 0] = '\0';
    if (name[0] == '\0' || name[0] == '#') return false;
    if (getpwnam(name)) return true;
    fprintf(stderr, "session: %s: there is no user %s\n", AUTOLOGIN_FILE, name);
    return false;
}

int main(int argc, char **argv) {
    char name[64] = "";
    init = getppid();
    if (geteuid() != 0) {
        fprintf(stderr, "session: only root can run this (init starts it: service start session)\n");
        return 1;
    }
    if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) < 0 || pipe2(sleepy, O_CLOEXEC | O_NONBLOCK) < 0) return 1;
    signal(SIGTERM, on_signal);
    signal(SIGCHLD, on_signal);
    signal(SIGPIPE, SIG_IGN);
    if (!take_display()) return told_to_end ? 0 : 1;
    service_ready();                            /* programs can connect to /display from now on */
    if (argc > 1) snprintf(name, sizeof(name), "%s", argv[1]);
    else if (!autologin(name, sizeof(name))) name[0] = '\0';

    int next = SESSION_DONE;
    while (!must_end()) {
        if (name[0] == '\0') {
            next = log_in(name, sizeof(name));
            if (next < 0) {                     /* the text console is all we have left */
                if (!must_end()) fprintf(stderr, "session: giving up. Type recovery to see how to repair it.\n");
                break;
            }
        }
        if (next == SESSION_DONE) {
            next = run_desktop(name);
            name[0] = '\0';
        }
        if (next == SESSION_TEXT_CONSOLE) break;
        if (next == SESSION_RESTART || next == SESSION_SHUT_DOWN) {
            /* init ends us first, and then does it. */
            if (init_request(next == SESSION_RESTART ? INIT_RESTART_MACHINE : INIT_POWER_OFF, "", "", NULL) == 0) {
                while (!must_end()) wait_a_moment();
            } else {
                fprintf(stderr, "session: cannot ask init: %s\n", strerror(errno));
            }
            next = SESSION_DONE;
        }
    }
    return 0;                                   /* closing the display brings the text console back */
}
