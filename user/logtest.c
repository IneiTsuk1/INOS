/* logtest: the system log (docs/logging.md): what log_write and log_read take and
   refuse, who sees which message, and the files that logd keeps. Run as root;
   the self-test does. */
#include "libc.h"
#include "log.h"
#include "sys/stat.h"
#include "sys/syscall.h"

#define GUEST 1000
#define OTHER 1001
#define WAIT_MS 8000                    /* logd looks once a second */

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

/* In a child of its own, as this user, without some rights. */
static bool apart(bool (*test)(void), uid_t uid, int denied) {
    int status;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (uid && (setgid(uid) < 0 || setuid(uid) < 0)) _exit(1);
        if (denied) deny(denied, 0);
        _exit(test() ? 0 : 1);
    }
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static long write_raw(uint32_t level, uint32_t flags, const char *topic, const char *text, uint32_t length) {
    struct log_message m = { .size = sizeof(m), .level = level, .flags = flags, .length = length,
                             .topic = (uint64_t)topic, .text = (uint64_t)text };
    return __syscall1(SYS_LOG_WRITE, (long)&m);
}

/* The newest message that has this text in it and that we may see. */
static const struct log_entry *find(const char *text) {
    static struct log_reader r;
    static struct log_entry e, found;
    bool any = false;
    r = (struct log_reader){ .from = 1 };
    while (log_next(&r, &e)) {
        if (strstr(e.text, text) == NULL) continue;
        found = e;
        any = true;
    }
    return any ? &found : NULL;
}

/* Texts that no earlier run left in the log. */
static char mark[32];
static const char *marked(const char *text) {
    static char out[4][80];
    static int next;
    char *at = out[next++ % 4];
    snprintf(at, sizeof(out[0]), "%s %s", mark, text);
    return at;
}

/* ---- Writing ----------------------------------------------------------------------- */

static void group_writing(void) {
    int64_t before = log_start_ms();
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    before += (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000 - 50;
    errno = 77;
    log_about("disk", LOG_ERROR, 0, "%s", marked("about a disk"));
    check(errno == 77, "logging leaves errno alone");
    const struct log_entry *e = find(marked("about a disk"));
    check(e && e->level == LOG_ERROR && strcmp(e->topic, "disk") == 0, "a message has its level and topic");
    check(e && e->pid == getpid() && e->uid == 0 && strcmp(e->program, "logtest") == 0, "and the kernel says who it is from");
    check(e && e->ms >= before && e->ms < before + 5000, "and when");
    log_debug("%s", marked("debug"));
    log_info("%s\n", marked("info"));
    log_warning("%s", marked("warning"));
    e = find(marked("debug"));
    bool ok = e && e->level == LOG_DEBUG;
    e = find(marked("info"));
    ok = ok && e && e->level == LOG_INFO && e->text[strlen(e->text) - 1] != '\n';
    e = find(marked("warning"));
    check(ok && e && e->level == LOG_WARNING && e->topic[0] == '\0', "each level has its function");

    char text[LOG_TEXT_MAX + 10];
    snprintf(text, sizeof(text), "%s\x1b[2J\nroot: forged", mark);
    check(write_raw(LOG_INFO, 0, NULL, text, (uint32_t)strlen(text)) == 0, "a message with control characters is taken");
    e = find("root: forged");
    check(e && strstr(e->text, " [2J root: forged") && e->pid == getpid(), "but they become spaces, so it stays one line");

    memset(text, 'x', sizeof(text));
    memcpy(text, mark, strlen(mark));
    check(write_raw(LOG_INFO, 0, NULL, text, LOG_TEXT_MAX + 1) == -EINVAL, "one that is too long: EINVAL");
    text[LOG_TEXT_MAX - 1] = (char)0xC3;            /* an a with dots, half of it too much */
    text[LOG_TEXT_MAX] = (char)0xA4;
    text[LOG_TEXT_MAX + 1] = '\0';
    log_info("%s", text);
    e = find("xxxxxxxx");
    check(e && strlen(e->text) == LOG_TEXT_MAX - 1, "the library cuts it, but no character in two");

    check(write_raw(LOG_INFO, 0, NULL, "x", 0) == -EINVAL, "an empty one: EINVAL");
    check(write_raw(LOG_ERROR + 1, 0, NULL, "x", 1) == -EINVAL, "a level that does not exist: EINVAL");
    check(write_raw(LOG_INFO, LOG_KERNEL, NULL, "x", 1) == -EINVAL, "nobody can speak as the kernel: EINVAL");
    check(write_raw(LOG_INFO, 0, "a topic of more than 15", "x", 1) < 0, "a topic that is too long is refused");
    check(write_raw(LOG_INFO, 0, NULL, (const char *)0x1000, 1) == -EFAULT, "a text that is not there: EFAULT");
}

static bool says_much(void) {
    int left_out = 0;
    for (int i = 0; i < 700; i++) left_out += write_raw(LOG_DEBUG, LOG_PRIVATE, NULL, "again and again", 15) == -EAGAIN;
    return left_out >= 200 && left_out < 700;
}

/* ---- Reading ------------------------------------------------------------------------- */

static void group_reading(void) {
    static char buffer[LOG_RECORD_MAX] __attribute__((aligned(8)));
    struct log_query q = { .size = sizeof(q), .room = LOG_RECORD_MAX - 1, .buffer = (uint64_t)buffer, .from = 1 };
    check(__syscall1(SYS_LOG_READ, (long)&q) == -EINVAL, "too little room for one message: EINVAL");
    q.room = LOG_RECORD_MAX;
    q.level = LOG_ERROR + 1;
    check(__syscall1(SYS_LOG_READ, (long)&q) == -EINVAL, "a level that does not exist: EINVAL");
    q.level = LOG_WARNING;
    uint64_t last = 0;
    bool in_order = true, fits = true, level = true, more = true;
    int count = 0;
    while (more) {
        long n = __syscall1(SYS_LOG_READ, (long)&q);
        if (n < 0) fits = false;
        if (n <= 0) break;
        for (long at = 0; at < n; ) {
            const struct log_record *r = (const void *)(buffer + at);
            if (r->size < sizeof(*r) || r->size > (unsigned long)(n - at) || r->text_at + r->length >= r->size ||
                ((const char *)r)[r->text_at + r->length] != '\0') {
                fits = more = false;
                break;
            }
            in_order = in_order && r->number > last;
            level = level && r->level >= LOG_WARNING;
            last = r->number;
            count++;
            at += r->size;
        }
    }
    check(count >= 2 && fits, "a small buffer gets them all, a few at a time");
    check(in_order, "in the order in which they came");
    check(level, "and only as bad as was asked for");
    uint64_t end = q.from;
    check(end > last && __syscall1(SYS_LOG_READ, (long)&q) == 0 && q.from >= end, "at the end there is nothing, at once");
}

static void group_printed(void) {
    printf("%s\n", marked("only printed"));
    fflush(stdout);
    check(find(marked("only printed")) == NULL, "what a program says to somebody at the shell is not logged");
}

/* ---- Who sees what -------------------------------------------------------------------- */

static bool guest_writes(void) {
    log_info("%s", marked("of guest"));
    log_about(NULL, LOG_INFO, LOG_PRIVATE, "%s", marked("of guest, private"));
    return find(marked("of guest")) != NULL;
}

static bool guest_sees_own(void) {
    return find(marked("of guest")) && find(marked("of guest, private"));
}

static bool guest_sees_system(void) {
    return find(marked("of root")) != NULL;
}

static bool guest_sees_kernel(void) {
    static struct log_reader r = { .from = 1 };
    struct log_entry e;
    while (log_next(&r, &e)) if (e.pid == 0 && (e.flags & LOG_KERNEL)) return true;
    return false;
}

static bool guest_sees_private(void) {
    return find(marked("for root alone")) != NULL;
}

static bool guest_sees_other(void) {
    return find(marked("of guest")) != NULL;
}

static bool limited_sees_itself(void) {
    log_info("%s", marked("of the app"));
    return find(marked("of the app")) != NULL;
}

static void group_rights(void) {
    log_info("%s", marked("of root"));
    log_about("secret", LOG_WARNING, LOG_PRIVATE, "%s", marked("for root alone"));
    check(apart(guest_writes, GUEST, 0), "guest can log something");
    check(apart(guest_sees_own, GUEST, 0), "and sees what their other programs said");
    check(apart(guest_sees_system, GUEST, 0) && apart(guest_sees_kernel, GUEST, 0), "and the system's messages");
    check(!apart(guest_sees_private, GUEST, 0), "but not those that are private");
    check(!apart(guest_sees_other, OTHER, 0), "another user does not see guest's");
    check(find(marked("of guest, private")) && find(marked("for root alone")), "root sees them all");
    check(!apart(guest_sees_own, GUEST, DENY_READ), "an app that may not read files does not see its user's messages");
    check(apart(guest_sees_system, GUEST, DENY_READ) && apart(limited_sees_itself, GUEST, DENY_READ), "only the system's and its own");
}

/* ---- Files ------------------------------------------------------------------------------- */

/* Wait until logd wrote this. */
static bool in_file(const char *path, const char *text) {
    for (int waited = 0; waited < WAIT_MS; waited += 200) {
        char line[LOG_LINE_MAX];
        FILE *f = fopen(path, "r");
        bool found = false;
        while (f && fgets(line, sizeof(line), f)) found = found || strstr(line, text) != NULL;
        if (f) fclose(f);
        if (found) return true;
        usleep(200000);
    }
    return false;
}

static bool is_file(const char *path, uid_t owner, mode_t mode) {
    struct stat st;
    return stat(path, &st) == 0 && st.st_uid == owner && (st.st_mode & 0777) == mode;
}

static bool seen;
static bool is_other(const struct log_entry *e, void *text) {
    if (strstr(e->text, text)) seen = true;
    return true;
}

static bool kept_has(const char *text) {
    seen = false;
    return log_kept(INT64_MAX, is_other, (void *)text) == 0 && seen;
}

static bool guest_keeps_own(void) {
    return kept_has(marked("of guest")) && kept_has(marked("of root"));
}

static bool guest_keeps_private(void) {
    return kept_has(marked("for root alone"));
}

static bool other_keeps(void) {
    return kept_has(marked("of guest"));
}

static void group_files(void) {
    char guests[64];
    snprintf(guests, sizeof(guests), LOG_DIR "/user-%d.log", GUEST);
    check(in_file(LOG_SYSTEM, marked("of root")), "logd keeps the system's messages on the disk");
    check(in_file(LOG_HIDDEN, marked("for root alone")) && in_file(guests, marked("of guest")), "and the others in files of their own");
    check(!in_file(LOG_SYSTEM, marked("for root alone")), "not where everyone may read them");
    check(is_file(LOG_SYSTEM, 0, 0644) && is_file(LOG_HIDDEN, 0, 0600) && is_file(guests, GUEST, 0600), "each file has the right owner and mode");
    check(apart(guest_keeps_own, GUEST, 0) && !apart(guest_keeps_private, GUEST, 0), "guest reads there what they may see");
    check(!apart(other_keeps, OTHER, 0), "and another user does not");
}

int main(void) {
    snprintf(mark, sizeof(mark), "logtest%d-%lx", getpid(), (unsigned long)time(NULL));
    group_writing();
    group_reading();
    group_printed();
    group_rights();
    check(apart(says_much, 0, 0), "a program that says too much is not heard for a while: EAGAIN");
    group_files();
    printf("logtest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
