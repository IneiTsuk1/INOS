/* servicetest: does init keep the order that /etc/services asks for? It adds
   lines to that file for services that are this program too, starts and stops
   them, and looks at what they write to a log when they start, get ready and
   end. The file is as before afterwards. Needs root.
     servicetest run NAME HOW [MS]    such a service. HOW: tell (that it is
                                      ready, after MS), never, job (ends after MS),
                                      fail (exit code 1), crash (the first
                                      time only), stubborn (ignores SIGTERM)    */
#include "libc.h"
#include "service.h"

#define SERVICES "/etc/services"
#define KEPT     "/etc/services.kept"
#define LOG      "/tmp/servicetest.log"
#define CRASHED  "/tmp/servicetest.crashed"

static int failures;

static void check(bool ok, const char *what) {
    printf("  %-64s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

/* ---- A service ---------------------------------------------------------------------- */

static const char *own_name;
static volatile sig_atomic_t told_to_end;

static void note(const char *what) {
    char line[64];
    int n = snprintf(line, sizeof(line), "%s-%s ", what, own_name);
    int fd = open(LOG, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    write(fd, line, (size_t)n);
    close(fd);
}

static void on_term(int sig) {
    (void)sig;
    told_to_end = 1;
}

static int serve(const char *how, int ms) {
    signal(SIGTERM, strcmp(how, "stubborn") == 0 ? SIG_IGN : on_term);
    note("start");
    if (strcmp(how, "fail") == 0) return 1;
    for (int waited = 0; waited < ms && !told_to_end; waited += 10) usleep(10 * 1000);
    if (strcmp(how, "job") == 0) {
        note("done");
        return 0;
    }
    if (strcmp(how, "never") != 0) {
        note("ready");
        service_ready();
    }
    if (strcmp(how, "crash") == 0 && access(CRASHED, F_OK) < 0) {
        close(open(CRASHED, O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
        usleep(200 * 1000);
        note("crash");
        return 1;
    }
    while (!told_to_end) usleep(10 * 1000);
    usleep(50 * 1000);                          /* so that a wrong order shows */
    note("end");
    return 0;
}

/* ---- The test ------------------------------------------------------------------------ */

static char listing[2048], reason[128];

static void add_line(const char *text) {
    size_t used = strlen(listing);
    snprintf(listing + used, sizeof(listing) - used, "%s\n", text);
}

static void keep_reason(const char *text) {
    snprintf(reason, sizeof(reason), "%s", text);
}

static int ask(enum init_message_type type, const char *name) {
    reason[0] = '\0';
    return init_request(type, name, "", keep_reason);
}

/* Does `service` say this of it? Within `ms`. */
static bool says(const char *name, const char *state, int ms) {
    for (;; ms -= 50) {
        char start[48];
        listing[0] = '\0';
        if (init_request(INIT_LIST, "", "", add_line) < 0) return false;
        snprintf(start, sizeof(start), "  %-10s ", name);
        const char *line = strstr(listing, start), *end = line ? strchr(line, '\n') : NULL;
        const char *found = line ? strstr(line, state) : NULL;
        if (found && found < end) return true;
        if (ms <= 0) return false;
        usleep(50 * 1000);
    }
}

static const char *log_text(void) {
    static char text[1024];
    int fd = open(LOG, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1);
    if (fd >= 0) close(fd);
    text[n > 0 ? n : 0] = '\0';
    return text;
}

static void log_is(const char *want, const char *what) {
    const char *got = log_text();
    check(strcmp(got, want) == 0, what);
    if (strcmp(got, want) != 0) printf("    the log says: %s\n", got);
    unlink(LOG);
}

/* The log has `first`, and `second` after it. */
static bool in_order(const char *text, const char *first, const char *second) {
    const char *a = strstr(text, first);
    return a && strstr(a, second);
}

static bool copy_file(const char *from, const char *to, const char *more) {
    static char text[4096];
    int in = open(from, O_RDONLY | O_CLOEXEC);
    ssize_t n = in < 0 ? -1 : read(in, text, sizeof(text));
    if (in >= 0) close(in);
    if (n < 0 || n == (ssize_t)sizeof(text)) return false;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) return false;
    bool ok = write(out, text, (size_t)n) == n && write(out, more, strlen(more)) == (ssize_t)strlen(more);
    return close(out) == 0 && ok;
}

static bool use(const char *lines) {
    return copy_file(KEPT, SERVICES, lines) && ask(INIT_RELOAD, "") == 0;
}

#define ME " /bin/servicetest run "

static void test_order(void) {
    printf("order:\n");
    check(use("t-top = manual needs=t-mid ready=tell" ME "top tell\n"          /* before what it needs, on purpose */
              "t-mid = manual needs=t-job ready=tell" ME "mid tell 300\n"
              "t-job = manual ready=end" ME "job job 300\n"
              "t-other = manual after=t-mid,t-job" ME "other tell\n"), "init reads the new lines");
    check(ask(INIT_START_SERVICE, "t-top") == 0, "starting one starts what it needs");
    log_is("start-job done-job start-mid ready-mid start-top ready-top ", "each when the one before is ready");
    check(says("t-job", "done", 0) && says("t-mid", "running", 0) && says("t-top", "running", 0), "service lists them");
    check(ask(INIT_START_SERVICE, "t-top") < 0 && errno == EBUSY, "one that runs is not started twice");

    check(ask(INIT_STOP_SERVICE, "t-mid") == 0, "stopping one");
    log_is("end-top end-mid ", "stops first what needs it");
    check(says("t-top", "waiting for t-mid", 0), "which then waits for it");
    check(ask(INIT_START_SERVICE, "t-mid") == 0 && says("t-top", "running", 3000), "and comes back with it");
    log_is("start-mid ready-mid start-top ready-top ", "in order, and the job is not done again");

    check(ask(INIT_STOP_SERVICE, "t-top") == 0 && ask(INIT_STOP_SERVICE, "t-mid") == 0, "all stop");
    unlink(LOG);
    check(ask(INIT_START_SERVICE, "t-other") == 0, "after= alone");
    usleep(200 * 1000);
    log_is("start-other ready-other ", "starts nothing else, and does not wait for it");
    ask(INIT_STOP_SERVICE, "t-other");
    unlink(LOG);
}

static void test_failures(void) {
    printf("failures:\n");
    unlink(CRASHED);
    check(use("t-base = manual ready=tell" ME "base crash\n"
              "t-user = manual needs=t-base ready=tell" ME "user tell\n"
              "t-never = manual ready=tell within=1" ME "never never\n"
              "t-wants = manual needs=t-never" ME "wants tell\n"
              "t-late = manual after=t-never ready=tell" ME "late tell\n"
              "t-bad = manual ready=tell" ME "bad fail\n"
              "t-stub = manual ready=tell" ME "stub stubborn\n"), "init reads the new lines");
    check(ask(INIT_START_SERVICE, "t-user") == 0, "one starts, and what it needs crashes");
    usleep(300 * 1000);
    check(says("t-user", "running", 5000) && says("t-base", "running", 0), "both run again");
    const char *text = log_text();
    const char *crash = strstr(text, "crash-base");
    check(crash && in_order(crash, "end-user", "start-base") && in_order(crash, "ready-base", "start-user"),
          "it ended before the other came back, and started after it");
    ask(INIT_STOP_SERVICE, "t-base");
    ask(INIT_STOP_SERVICE, "t-user");
    unlink(LOG);

    check(ask(INIT_START_SERVICE, "t-bad") < 0 && strstr(reason, "t-bad failed"), "service start says that one failed");
    ask(INIT_STOP_SERVICE, "t-bad");
    check(says("t-bad", "stopped", 0), "and it can be stopped while it waits for its next try");
    unlink(LOG);

    /* Its clients are not kept waiting: others are answered meanwhile. */
    pid_t pid = fork();
    if (pid == 0) _exit(ask(INIT_START_SERVICE, "t-never") < 0 && strstr(reason, "t-never failed") ? 0 : 1);
    check(says("t-never", "starting", 1000), "init answers while one is starting");
    check(ask(INIT_START_SERVICE, "t-late") == 0, "one that comes after it starts");
    int status = -1;
    check(waitpid(pid, &status, 0) == pid && status == 0, "one that never gets ready has failed, in time");
    text = log_text();
    check(in_order(text, "start-never", "end-never") && in_order(text, "end-never", "start-late"), "and the other did not start before that");
    check(!says("t-wants", "running", 0) && says("t-wants", "stopped", 0), "what needs it did not start");
    ask(INIT_STOP_SERVICE, "t-never");
    ask(INIT_STOP_SERVICE, "t-late");
    unlink(LOG);

    check(ask(INIT_START_SERVICE, "t-stub") == 0, "one that ignores SIGTERM");
    pid = fork();
    if (pid == 0) _exit(ask(INIT_STOP_SERVICE, "t-stub") == 0 ? 0 : 1);
    check(says("t-stub", "stopping", 1000), "init answers while one is stopping");
    check(waitpid(pid, &status, 0) == pid && status == 0 && says("t-stub", "stopped", 0), "and kills it in the end");
    unlink(LOG);
}

static void test_mistakes(void) {
    printf("mistakes in /etc/services:\n");
    check(use("t-one = manual needs=t-two" ME "one tell\n"
              "t-two = manual needs=t-one" ME "two tell\n"
              "t-lost = manual needs=t-nosuch" ME "lost tell\n"
              "t-first = manual after=t-second" ME "first tell\n"
              "t-second = manual after=t-first" ME "second tell\n"
              "t-wrong = manual ready=soon" ME "wrong tell\n"), "init reads the new lines");
    check(ask(INIT_START_SERVICE, "t-one") < 0 && strstr(reason, "cannot start"), "two that need each other do not start");
    check(ask(INIT_START_SERVICE, "t-lost") < 0 && strstr(reason, "cannot start"), "nor one that needs what is not there");
    check(ask(INIT_START_SERVICE, "t-wrong") < 0 && errno == ENOENT, "a wrong line is no service");
    check(ask(INIT_START_SERVICE, "t-first") == 0 && ask(INIT_START_SERVICE, "t-second") == 0, "two that come after each other start");
    check(!use("") && errno == EBUSY && strstr(reason, "stop it first"), "a list without one that runs is refused");
    check(says("t-first", "running", 0), "and init keeps the old one");
    ask(INIT_STOP_SERVICE, "t-first");
    ask(INIT_STOP_SERVICE, "t-second");
    unlink(LOG);
}

int main(int argc, char **argv) {
    if (argc >= 4 && strcmp(argv[1], "run") == 0) {
        own_name = argv[2];
        return serve(argv[3], argc > 4 ? atoi(argv[4]) : 0);
    }
    if (geteuid() != 0 || !copy_file(SERVICES, KEPT, "")) {
        fprintf(stderr, "servicetest: cannot change %s: only root may\n", SERVICES);
        return 1;
    }
    unlink(LOG);
    test_order();
    test_failures();
    test_mistakes();
    check(use(""), "the old list is back");
    unlink(KEPT);
    unlink(CRASHED);
    printf("servicetest: %d failed\n", failures);
    return failures != 0;
}
