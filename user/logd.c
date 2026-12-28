/* logd: keeps the system log on the disk (docs/logging.md). init starts it with
   the machine. The kernel has the log in memory, and a program says something
   without waiting for us; we look once a second for what is new, and write it
   to the files in /var/log (lib/log.h says which). */
#include "libc.h"
#include "log.h"
#include "service.h"
#include "sys/stat.h"

#define LOOK_US   1000000
#define FILE_MAX  (256 * 1024)          /* then it becomes FILE.old */
#define STATE     LOG_DIR "/.next"      /* where we are, if we have to start again */
#define ENDED     LOG_DIR "/.ended"     /* there while the machine is off, if it went off in order */

static volatile sig_atomic_t stop;
static FILE *out;                       /* the file written last */
static char out_path[64];
static bool failed;                     /* said so already */

static void on_signal(int sig) {
    (void)sig;
    stop = 1;
}

static void could_not(const char *path) {
    if (!failed) log_error("%s: %s: some messages are not kept", path, strerror(errno));
    failed = true;                      /* once: each complaint is one more to write */
}

static void close_out(void) {
    if (out && fclose(out) != 0) could_not(out_path);
    out = NULL;
}

/* Open the file for this message, unless it is open. Only root can make names in
   LOG_DIR, so nobody can have put a link there. */
static bool open_for(const struct log_entry *e) {
    char path[64], old[72];
    struct stat st;
    log_file_for(e, path, sizeof(path));
    if (out && strcmp(path, out_path) == 0) return true;
    close_out();
    snprintf(out_path, sizeof(out_path), "%s", path);
    if (stat(path, &st) == 0 && st.st_size > FILE_MAX) {
        snprintf(old, sizeof(old), "%s.old", path);
        rename(path, old);
    }
    bool shared = strcmp(path, LOG_SYSTEM) == 0, user = strcmp(path, LOG_HIDDEN) != 0 && !shared;
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, shared ? 0644 : 0600);
    /* Whoever's messages they are may read them, and nobody else. */
    if (fd >= 0 && (fchmod(fd, shared ? 0644 : 0600) < 0 || (user && fchown(fd, e->uid, 0) < 0))) {
        close(fd);
        fd = -1;
    }
    out = fd >= 0 ? fdopen(fd, "a") : NULL;
    if (out == NULL) {
        if (fd >= 0) close(fd);
        could_not(path);
    }
    return out != NULL;
}

static void save_state(uint64_t next) {
    FILE *f = fopen(STATE, "we");
    if (f == NULL) return;
    fprintf(f, "%lld %llu\n", (long long)log_start_ms(), (unsigned long long)next);
    fclose(f);
}

/* Where to go on: at the first message, unless we wrote some since the machine
   started, and crashed. */
static uint64_t load_state(void) {
    long long start = 0;
    unsigned long long next = 1;
    FILE *f = fopen(STATE, "re");
    if (f == NULL) return 1;
    int n = fscanf(f, "%lld %llu", &start, &next);
    fclose(f);
    long long apart = start - (long long)log_start_ms();
    return n == 2 && next > 0 && apart > -5 && apart < 5 ? next : 1;
}

static void write_new(struct log_reader *r) {
    static struct log_entry e;
    char line[LOG_LINE_MAX];
    uint64_t before = r->from;
    while (log_next(r, &e)) {
        if (!open_for(&e)) continue;
        log_format(&e, line, sizeof(line));
        if (fputs(line, out) == EOF) could_not(out_path);
    }
    close_out();
    if (r->lost) log_warning("Some messages came too fast, and are not in the files");
    r->lost = false;
    if (r->from != before) save_state(r->from);
}

int main(void) {
    static struct log_reader reader;
    if (geteuid() != 0) {
        fprintf(stderr, "logd: only root can run this (init does)\n");
        return 1;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    umask(022);
    mkdir("/var", 0755);
    if (mkdir(LOG_DIR, 0755) < 0 && errno != EEXIST) {
        log_error("%s: %s: the log is not kept", LOG_DIR, strerror(errno));
        return 0;                       /* starting again would not help */
    }
    bool first_time = access(STATE, F_OK) != 0;
    reader.from = load_state();
    bool in_order = unlink(ENDED) == 0;
    if (reader.from == 1) {
        if (!first_time && !in_order) log_warning("INOS was not shut down properly the last time");
        log_info("INOS started");
    } else {
        log_warning("The log service starts again");
    }
    service_ready();
    while (!stop) {
        write_new(&reader);
        usleep(LOOK_US);
    }
    log_info("INOS is shutting down");
    write_new(&reader);
    int fd = open(ENDED, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);
    return 0;
}
