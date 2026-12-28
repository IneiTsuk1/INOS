#include "log.h"
#include "lock.h"
#include "string.h"
#include "tsc.h"

/* Records one after another in a ring of bytes, each a struct log_record with its
   text, a multiple of 8 bytes long. The oldest go when a new one needs the
   room. The kernel has a ring of its own, so that no program can push its
   messages out. */
#define KERNEL_SIZE  (96 * 1024)
#define PROGRAM_SIZE (160 * 1024)

struct ring {
    char *bytes;
    uint64_t size;
    uint64_t first, end;            /* the oldest record, and where the next goes: bytes ever written */
    uint64_t dropped;               /* the number of the newest that is gone */
};

static char kernel_bytes[KERNEL_SIZE], program_bytes[PROGRAM_SIZE];
static struct ring kernel_ring = { .bytes = kernel_bytes, .size = KERNEL_SIZE };
static struct ring program_ring = { .bytes = program_bytes, .size = PROGRAM_SIZE };
static uint64_t next_number = 1;

/* Guards all of the above, and the log_limits. Nothing is called with it held
   that could print. */
static struct lock log_lock;
LOCK_STATS(log, &log_lock, "log");

static void ring_read(const struct ring *r, uint64_t at, void *out, size_t length) {
    size_t start = at % r->size, before_end = r->size - start;
    size_t n = length < before_end ? length : before_end;
    memcpy(out, r->bytes + start, n);
    memcpy((char *)out + n, r->bytes, length - n);
}

static void ring_write(struct ring *r, const void *data, size_t length) {
    size_t start = r->end % r->size, before_end = r->size - start;
    size_t n = length < before_end ? length : before_end;
    memcpy(r->bytes + start, data, n);
    memcpy(r->bytes, (const char *)data + n, length - n);
    r->end += length;
}

static void copy_name(char *out, size_t size, const char *name) {
    size_t n = 0;
    while (name && name[n] && n + 1 < size) {
        out[n] = name[n] > ' ' && name[n] != 127 ? name[n] : '_';
        n++;
    }
    memset(out + n, 0, size - n);
}

/* The caller holds log_lock. */
static void add(struct ring *ring, const struct log_origin *who, int level, uint32_t flags,
                const char *topic, const char *text, size_t length) {
    static const char zeros[8];
    if (length > LOG_TEXT_MAX) {
        length = LOG_TEXT_MAX;
        while (length > 0 && ((unsigned char)text[length] & 0xC0) == 0x80) length--;    /* not half a character */
    }
    struct log_record r = { .text_at = sizeof(r), .number = next_number++, .time_ns = (int64_t)tsc_now(),
                            .pid = who->pid, .uid = who->uid, .level = (uint32_t)level, .flags = flags,
                            .length = (uint32_t)length };
    r.size = (uint32_t)((sizeof(r) + length + 8) & ~(size_t)7);         /* with at least one '\0' */
    copy_name(r.program, sizeof(r.program), who->program);
    copy_name(r.topic, sizeof(r.topic), topic);
    while (ring->end + r.size - ring->first > ring->size) {
        struct log_record old;
        ring_read(ring, ring->first, &old, sizeof(old));
        ring->first += old.size;
        ring->dropped = old.number;
    }
    ring_write(ring, &r, sizeof(r));
    ring_write(ring, text, length);
    ring_write(ring, zeros, r.size - sizeof(r) - length);
}

/* The caller holds log_lock. */
static bool within_limit(const struct log_origin *who, struct log_limit *limit) {
    uint64_t now = tsc_now();
    if (now - limit->since > LOG_LIMIT_MS * tsc_per_ms) {
        if (limit->left_out > 0) {
            char text[64] = "";
            uint32_t n = limit->left_out;
            char digits[12];
            int count = 0;
            for (; n > 0; n /= 10) digits[count++] = (char)('0' + n % 10);
            size_t at = 0;
            while (count > 0) text[at++] = digits[--count];
            static const char rest[] = " messages were left out: too many at once";
            memcpy(text + at, rest, sizeof(rest) - 1);
            add(&program_ring, who, LOG_WARNING, 0, "log", text, at + sizeof(rest) - 1);
        }
        *limit = (struct log_limit){ .since = now };
    }
    if (limit->count < LOG_LIMIT_COUNT) {
        limit->count++;
        return true;
    }
    limit->left_out++;
    return false;
}

bool log_add(const struct log_origin *who, struct log_limit *limit, int level, uint32_t flags,
             const char *topic, const char *text, size_t length) {
    lock_acquire(&log_lock);
    bool ok = limit == NULL || within_limit(who, limit);
    if (ok) add(flags & LOG_KERNEL ? &kernel_ring : &program_ring, who, level, flags, topic, text, length);
    lock_release(&log_lock);
    return ok;
}

void log_clean(char *text, size_t length) {
    for (size_t i = 0; i < length; i++) if ((unsigned char)text[i] < ' ' || text[i] == 127) text[i] = ' ';
}

/* ---- Lines that were printed --------------------------------------------------- */

static bool hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* Is there an address of the kernel in it? Those tell a program where the kernel
   is, which KASLR hides. They have 16 digits, and start with ffff. */
static bool has_kernel_address(const char *text, size_t length) {
    size_t run = 0;
    for (size_t i = 0; i < length; i++) {
        run = hex_digit(text[i]) ? run + 1 : 0;
        if (run < 16) continue;
        const char *start = text + i - 15;
        if ((start[0] | 0x20) == 'f' && (start[1] | 0x20) == 'f' && (start[2] | 0x20) == 'f' &&
            (start[3] | 0x20) == 'f') return true;
    }
    return false;
}

static bool name_character(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '/';
}

/* "[topic] text" or "topic: text": take the topic off, in small letters, as
   some drivers write their name in capitals. */
static void take_topic(const char **text, size_t *length, char topic[LOG_NAME_MAX]) {
    const char *t = *text;
    size_t n = *length, start = n > 0 && t[0] == '[', i = start, after;
    topic[0] = '\0';
    while (i < n && name_character(t[i])) i++;
    if (i == start || i - start >= LOG_NAME_MAX) return;
    if (start) {
        if (i >= n || t[i] != ']') return;
        after = i + 1;
    } else {
        if (i + 1 >= n || t[i] != ':' || t[i + 1] != ' ') return;
        after = i + 2;
    }
    for (size_t k = start; k < i; k++) {
        topic[k - start] = t[k] >= 'A' && t[k] <= 'Z' ? (char)(t[k] | 0x20) : t[k];
    }
    topic[i - start] = '\0';
    while (after < n && t[after] == ' ') after++;
    *text = t + after;
    *length = n - after;
}

static void trim(const char **text, size_t *length) {
    while (*length > 0 && **text == ' ') (*text)++, (*length)--;
    while (*length > 0 && (*text)[*length - 1] == ' ') (*length)--;
}

void log_kernel_line(const struct log_origin *program, int level, const char *text, size_t length) {
    static const struct log_origin kernel = { 0, 0, "kernel" };
    char topic[LOG_NAME_MAX];
    trim(&text, &length);
    take_topic(&text, &length, topic);
    if (length == 0) return;
    uint32_t flags = LOG_KERNEL | (has_kernel_address(text, length) ? LOG_PRIVATE : 0);
    /* What went wrong in a program is about that program, and for its user. */
    bool about_it = program && strcmp(topic, "user") == 0;
    if (about_it) topic[0] = '\0';
    if (strcmp(topic, "kernel") == 0) topic[0] = '\0';
    log_add(about_it ? program : &kernel, NULL, level, flags, topic, text, length);
}

bool log_program_line(const struct log_origin *who, struct log_limit *limit, int level,
                      const char *text, size_t length) {
    trim(&text, &length);
    size_t name = strlen(who->program);         /* "httpd: ..." from httpd says it twice */
    if (length > name + 2 && memcmp(text, who->program, name) == 0 && text[name] == ':' && text[name + 1] == ' ') {
        text += name + 2;
        length -= name + 2;
        trim(&text, &length);
    }
    if (length == 0) return true;
    return log_add(who, limit, level, has_kernel_address(text, length) ? LOG_PRIVATE : 0, NULL, text, length);
}

/* ---- Reading ---------------------------------------------------------------------- */

static int64_t tsc_to_ns(uint64_t tsc) {
    if (tsc_per_ms == 0) return 0;
    return (int64_t)(tsc / tsc_per_ms * 1000000ull + tsc % tsc_per_ms * 1000000ull / tsc_per_ms);
}

size_t log_collect(char *out, size_t room, uint64_t *from, uint32_t level, log_visible visible,
                   const void *context, bool *lost) {
    const struct ring *rings[2] = { &kernel_ring, &program_ring };
    struct log_record next[2];
    uint64_t at[2];
    size_t used = 0;
    lock_acquire(&log_lock);
    *lost = *from <= kernel_ring.dropped || *from <= program_ring.dropped;
    for (int i = 0; i < 2; i++) {
        for (at[i] = rings[i]->first; at[i] < rings[i]->end; at[i] += next[i].size) {
            ring_read(rings[i], at[i], &next[i], sizeof(next[i]));
            if (next[i].number >= *from) break;
        }
    }
    for (;;) {
        /* The older of the two next ones. */
        bool have0 = at[0] < rings[0]->end, have1 = at[1] < rings[1]->end;
        if (!have0 && !have1) {
            if (*from < next_number) *from = next_number;
            break;
        }
        int i = !have0 || (have1 && next[1].number < next[0].number);
        struct log_record *r = &next[i];
        if (r->level >= level && visible(r, context)) {
            if (r->size > room - used) break;
            ring_read(rings[i], at[i], out + used, r->size);
            int64_t ns = tsc_to_ns((uint64_t)r->time_ns);
            memcpy(out + used + offsetof(struct log_record, time_ns), &ns, sizeof(ns));
            used += r->size;
        }
        *from = r->number + 1;
        at[i] += r->size;
        if (at[i] < rings[i]->end) ring_read(rings[i], at[i], r, sizeof(*r));
    }
    lock_release(&log_lock);
    return used;
}
