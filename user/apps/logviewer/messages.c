/* Log Viewer: the messages. They stay in memory as long as there is room for
   them, and `shown` has the numbers of those that the filter lets through. */
#include "viewer.h"

#define MOST  8000                      /* when there are more, */
#define DROP  1000                      /* this many of the oldest go */
#define FIRST_USER 1000                 /* people's accounts start here (adduser.c) */
#define NOBODY     65534

static struct message *all;
static int *shown;
static int count;
static struct filter filter = { .level = LOG_INFO, .text = "", .pid = -1 };
static struct log_reader reader;
int messages_shown, messages_warnings, messages_errors;

const struct message *messages_at(int i) {
    return i >= 0 && i < messages_shown ? &all[shown[i]] : NULL;
}

enum whose message_whose(const struct message *m) {
    if (m->pid == 0) return KERNELS;
    return m->uid < FIRST_USER || m->uid == NOBODY ? SERVICES : PROGRAMS;
}

static bool fits(const struct message *m) {
    if (m->level < filter.level || (filter.pid >= 0 && m->pid != filter.pid)) return false;
    if (filter.whose != EVERYBODYS && message_whose(m) != filter.whose) return false;
    if (filter.program[0] && strcmp(filter.program, m->program) != 0) return false;
    return filter.text[0] == '\0' || strcasestr(m->text, filter.text) || strcasestr(m->program, filter.text) ||
           strcasestr(m->topic, filter.text);
}

static void show_if_it_fits(int i) {
    if (!fits(&all[i])) return;
    shown[messages_shown++] = i;
    messages_warnings += all[i].level == LOG_WARNING;
    messages_errors += all[i].level == LOG_ERROR;
}

void messages_filter(const struct filter *f) {
    if (f != &filter) filter = *f;
    messages_shown = messages_warnings = messages_errors = 0;
    for (int i = 0; i < count; i++) show_if_it_fits(i);
}

static bool add(const struct log_entry *e, void *context) {
    (void)context;
    if (count == MOST) {
        for (int i = 0; i < DROP; i++) free(all[i].text);
        memmove(all, all + DROP, (MOST - DROP) * sizeof(*all));
        count -= DROP;
        messages_filter(&filter);
    }
    struct message *m = &all[count];
    *m = (struct message){ .ms = e->ms, .level = e->level, .pid = e->pid, .uid = e->uid, .text = strdup(e->text) };
    if (m->text == NULL) return false;
    memcpy(m->program, e->program, sizeof(m->program));
    memcpy(m->topic, e->topic, sizeof(m->topic));
    show_if_it_fits(count++);
    return true;
}

int messages_new(void) {
    static struct log_entry e;
    int n = 0;
    while (log_next(&reader, &e) && add(&e, NULL)) n++;
    if (reader.lost) {
        e = (struct log_entry){ .ms = time(NULL) * 1000ll, .level = LOG_WARNING, .pid = getpid(), .uid = getuid(), .program = "logviewer",
                                .text = "Some messages came too fast to show" };
        reader.lost = false;
        n += add(&e, NULL);
    }
    return n;
}

bool messages_load(bool earlier) {
    for (int i = 0; all && i < count; i++) free(all[i].text);
    count = 0;
    if (all == NULL) all = malloc(MOST * sizeof(*all));
    if (shown == NULL) shown = malloc(MOST * sizeof(*shown));
    if (all == NULL || shown == NULL) return false;
    messages_shown = messages_warnings = messages_errors = 0;
    if (earlier) log_kept(log_start_ms(), add, NULL);
    memset(&reader, 0, sizeof(reader));
    reader.from = 1;
    messages_new();
    return true;
}

void message_time(const struct message *m, char *out, size_t size) {
    time_t second = (time_t)(m->ms / 1000), now = time(NULL);
    struct tm t, today;
    gmtime_r(&second, &t);
    gmtime_r(&now, &today);
    bool same = t.tm_year == today.tm_year && t.tm_yday == today.tm_yday;
    if (same) snprintf(out, size, "%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec);
    else snprintf(out, size, "%02d-%02d %02d:%02d:%02d", t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

int message_line(const struct message *m, char *out, size_t size) {
    struct log_entry e = { .ms = m->ms, .level = m->level, .pid = m->pid, .uid = m->uid };
    memcpy(e.program, m->program, sizeof(e.program));
    memcpy(e.topic, m->topic, sizeof(e.topic));
    snprintf(e.text, sizeof(e.text), "%s", m->text);
    return log_format(&e, out, size);
}
