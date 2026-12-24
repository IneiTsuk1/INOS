#include "desktop.h"
#include "panel.h"

/* Starting programs: the panels, those that start with the desktop, and what
   the launcher and the dock ask for. */

#define STARTUP_FILE "/etc/startup"
#define NOTICE_US    6000000        /* how long a notice shows */
#define QUICK_US     5000000        /* a panel that ends sooner than this ... */
#define MOST_QUICK   3              /* ... so many times in a row is not started again */

/* The bar, the dock and the launcher: started again when they end. */
static struct panel_program { const char *path; pid_t pid; int64_t since; int quick; } parts[] = {
    { .path = "/bin/topbar" }, { .path = "/bin/dock" }, { .path = "/bin/launcher" },
};
#define PARTS ((int)(sizeof(parts) / sizeof(parts[0])))

/* ---- Starting programs ----------------------------------------------------------------- */

static char notice[80];             /* what went wrong, on the bar */
static int64_t notice_until;

void show_notice(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(notice, sizeof(notice), format, arguments);
    va_end(arguments);
    fprintf(stderr, "desktop: %s\n", notice);
    notice_until = now_us() + NOTICE_US;
    windows_changed();
}

/* What we started, to say which one crashed. */
static struct { pid_t pid; char name[24]; } started[MAX_CLIENTS];

/* Its process number, or -1 and a notice. */
static pid_t start_program(const char *path, const char *arguments) {
    struct spawn_request r = { path, arguments, { -1, -1, -1 }, 0 };
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    char app[24];                           /* `app run NAME` becomes that app */
    if (strcmp(path, "/bin/app") == 0 && sscanf(arguments, "run %23s", app) == 1) name = app;
    pid_t pid = spawn(&r);
    if (pid < 0) {
        show_notice("Could not start %s: %s", name, strerror(errno));
        return -1;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (started[i].pid != 0) continue;
        started[i].pid = pid;
        snprintf(started[i].name, sizeof(started[i].name), "%s", name);
        break;
    }
    return pid;
}

static void start_part(struct panel_program *p) {
    p->since = now_us();
    p->pid = start_program(p->path, "");
}

const char *current_notice(void) {
    return notice;
}

static void program_ended(pid_t pid, int status) {
    int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    bool crash = sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGABRT;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (started[i].pid != pid) continue;
        started[i].pid = 0;
        if (crash) show_notice("%s crashed: %s", started[i].name, strsignal(sig));
    }
    for (int i = 0; i < PARTS && !quitting(); i++) {
        struct panel_program *p = &parts[i];
        if (p->pid != pid) continue;
        p->quick = now_us() - p->since < QUICK_US ? p->quick + 1 : 0;
        if (p->quick < MOST_QUICK) {
            start_part(p);
        } else {
            p->pid = -1;
            show_notice("%s keeps ending, and is not started again", p->path);
        }
    }
}

int shell_tick(void) {
    int status;
    for (pid_t pid; (pid = waitpid(-1, &status, WNOHANG)) > 0; ) program_ended(pid, status);
    if (notice[0] == '\0') return -1;
    int64_t left = notice_until - now_us();
    if (left > 0) return (int)(left / 1000) + 1;
    notice[0] = '\0';
    windows_changed();
    return -1;
}

/* `text` without the spaces around it. */
static char *trim(char *text) {
    while (*text && isspace((unsigned char)*text)) text++;
    size_t n = strlen(text);
    while (n > 0 && isspace((unsigned char)text[n - 1])) text[--n] = '\0';
    return text;
}

/* "program arguments". A program without a '/' in its name is in /bin. */
void start_command(char *line) {
    char *command = trim(line), path[128];
    if (*command == '\0' || *command == '#') return;
    char *arguments = command + strcspn(command, " \t");
    if (*arguments) *arguments++ = '\0';
    snprintf(path, sizeof(path), "%s%s", strchr(command, '/') ? "" : "/bin/", command);
    start_program(path, trim(arguments));
}

void start_terminal(void) {
    start_program("/bin/terminal", "");
}

/* The panels, and then the programs in the user's own list, or everyone's. */
void shell_start(bool after_crash) {
    char own[128], line[256];
    for (int i = 0; i < PARTS; i++) start_part(&parts[i]);
    snprintf(own, sizeof(own), "%s/.startup", getenv("HOME") ? getenv("HOME") : "");
    FILE *f = fopen(own, "re");
    if (f == NULL) f = fopen(STARTUP_FILE, "re");
    while (f && fgets(line, sizeof(line), f)) start_command(line);
    if (f) fclose(f);
    if (after_crash) show_notice("The desktop crashed and was started again");
}
