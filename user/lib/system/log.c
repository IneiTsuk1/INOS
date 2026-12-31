#include "libc.h"
#include "log.h"
#include "sys/syscall.h"

#define NOBODY     65534
#define FIRST_USER 1000                 /* as in the kernel's kernel/syscall/sys_log.c */

static const char *const level_names[] = { "debug", "info", "warning", "error" };

const char *log_level_name(int level) {
    return level >= LOG_DEBUG && level <= LOG_ERROR ? level_names[level] : "?";
}

int log_level_from(const char *name) {
    for (int i = LOG_DEBUG; i <= LOG_ERROR; i++) if (strcmp(name, level_names[i]) == 0) return i;
    return -1;
}

/* ---- Writing ----------------------------------------------------------------------- */

static void say(const char *topic, int level, int flags, const char *format, va_list args) {
    char text[LOG_TEXT_MAX + 2], name[LOG_NAME_MAX];
    int error = errno, n = vsnprintf(text, sizeof(text), format, args);
    if (n > LOG_TEXT_MAX) {
        n = LOG_TEXT_MAX;
        while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;           /* no half character */
    }
    while (n > 0 && text[n - 1] == '\n') n--;
    if (n > 0) {
        snprintf(name, sizeof(name), "%s", topic ? topic : "");
        struct log_message m = { .size = sizeof(m), .level = (uint32_t)level, .flags = (uint32_t)flags,
                                 .length = (uint32_t)n, .topic = (uint64_t)name, .text = (uint64_t)text };
        __syscall1(SYS_LOG_WRITE, (long)&m);
    }
    errno = error;
}

#define SAY(topic, level, flags) do {               \
        va_list args;                               \
        va_start(args, format);                     \
        say(topic, level, flags, format, args);     \
        va_end(args);                               \
    } while (0)

void log_debug(const char *format, ...) { SAY(NULL, LOG_DEBUG, 0); }
void log_info(const char *format, ...) { SAY(NULL, LOG_INFO, 0); }
void log_warning(const char *format, ...) { SAY(NULL, LOG_WARNING, 0); }
void log_error(const char *format, ...) { SAY(NULL, LOG_ERROR, 0); }
void log_about(const char *topic, int level, int flags, const char *format, ...) { SAY(topic, level, flags); }

/* ---- Reading ------------------------------------------------------------------------- */

static int64_t clock_ms(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int64_t log_start_ms(void) {
    static int64_t start;               /* always the same answer, for who compares */
    if (start == 0) start = clock_ms(CLOCK_REALTIME) - clock_ms(CLOCK_MONOTONIC);
    return start;
}

bool log_next(struct log_reader *r, struct log_entry *out) {
    if (r->at >= r->length) {
        struct log_query q = { .size = sizeof(q), .room = sizeof(r->buffer), .buffer = (uint64_t)r->buffer, .from = r->from };
        long n = __syscall1(SYS_LOG_READ, (long)&q);
        r->at = r->length = 0;
        if (n < 0) return false;
        /* Read from the start, it is no surprise that the oldest are gone. */
        if (q.lost && r->from > 1) r->lost = true;
        r->from = q.from;
        if (n == 0) return false;
        r->length = (size_t)n;
    }
    const struct log_record *k = (const void *)(r->buffer + r->at);
    *out = (struct log_entry){ .ms = log_start_ms() + k->time_ns / 1000000, .level = (int)k->level, .flags = (int)k->flags,
                               .pid = k->pid, .uid = k->uid };
    memcpy(out->program, k->program, sizeof(out->program));
    memcpy(out->topic, k->topic, sizeof(out->topic));
    snprintf(out->text, sizeof(out->text), "%s", (const char *)k + k->text_at);
    r->at += k->size;
    return true;
}

/* ---- Files ---------------------------------------------------------------------------- */

void log_file_for(const struct log_entry *e, char *out, size_t size) {
    if (e->uid >= FIRST_USER && e->uid != NOBODY) snprintf(out, size, LOG_DIR "/user-%u.log", e->uid);
    else snprintf(out, size, "%s", e->flags & LOG_PRIVATE ? LOG_HIDDEN : LOG_SYSTEM);
}

int log_format(const struct log_entry *e, char *out, size_t size) {
    time_t second = (time_t)(e->ms / 1000);
    struct tm t;
    gmtime_r(&second, &t);
    return snprintf(out, size, "%04d-%02d-%02d %02d:%02d:%02d.%03d %s %s %d %u %s %s\n", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                    t.tm_hour, t.tm_min, t.tm_sec, (int)(e->ms % 1000), log_level_name(e->level), e->program[0] ? e->program : "?",
                    e->pid, e->uid, e->topic[0] ? e->topic : "-", e->text);
}

bool log_parse(const char *line, struct log_entry *out) {
    struct tm t = { 0 };
    int ms, at = 0;
    char level[12];
    *out = (struct log_entry){ 0 };
    if (sscanf(line, "%4d-%2d-%2d %2d:%2d:%2d.%3d %11s %15s %d %u %15s %n", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min,
               &t.tm_sec, &ms, level, out->program, &out->pid, &out->uid, out->topic, &at) != 12 || at == 0) return false;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    out->level = log_level_from(level);
    if (out->level < 0 || t.tm_mon < 0 || t.tm_mon > 11 || t.tm_mday < 1 || t.tm_mday > 31) return false;
    out->ms = (int64_t)timegm(&t) * 1000 + ms;
    if (strcmp(out->topic, "-") == 0) out->topic[0] = '\0';
    snprintf(out->text, sizeof(out->text), "%s", line + at);
    out->text[strcspn(out->text, "\n")] = '\0';
    return true;
}

/* One of the files, and the next message in it. */
struct source {
    FILE *file;
    struct log_entry next;
};

static bool advance(struct source *s) {
    char line[LOG_LINE_MAX + 2];
    while (fgets(line, sizeof(line), s->file)) if (log_parse(line, &s->next)) return true;
    fclose(s->file);
    s->file = NULL;
    return false;
}

#define MOST_SOURCES 32

int log_kept(int64_t before_ms, bool (*each)(const struct log_entry *e, void *context), void *context) {
    struct source *sources = calloc(MOST_SOURCES, sizeof(*sources));
    DIR *dir = opendir(LOG_DIR);
    struct dirent *d;
    int count = 0;
    if (sources == NULL || dir == NULL) {
        if (dir) closedir(dir);
        free(sources);
        return -1;
    }
    while (count < MOST_SOURCES && (d = readdir(dir)) != NULL) {
        char path[PATH_MAX];
        if (strstr(d->d_name, ".log") == NULL) continue;
        snprintf(path, sizeof(path), LOG_DIR "/%s", d->d_name);
        sources[count].file = fopen(path, "re");
        if (sources[count].file && advance(&sources[count])) count++;
    }
    closedir(dir);
    bool on = true;
    while (on) {                        /* each file is in order: take the oldest of the next ones */
        struct source *oldest = NULL;
        for (int i = 0; i < count; i++) {
            if (sources[i].file && (oldest == NULL || sources[i].next.ms < oldest->next.ms)) oldest = &sources[i];
        }
        if (oldest == NULL) break;
        if (oldest->next.ms < before_ms) on = each(&oldest->next, context);
        advance(oldest);
    }
    for (int i = 0; i < count; i++) if (sources[i].file) fclose(sources[i].file);
    free(sources);
    return count > 0 ? 0 : -1;
}
