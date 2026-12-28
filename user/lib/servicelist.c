#include "servicelist.h"
#include "libc.h"

#define READY_SECONDS 15
#define MOST_SECONDS  3600

static const char *const when_names[] = { "boot", "desktop", "manual" };
static const char *const ready_names[] = { "start", "tell", "end" };

const char *service_when_name(enum service_when when) {
    return when_names[when];
}

int service_list_find(const struct service_list *list, const char *name) {
    for (int i = 0; i < list->count; i++) if (strcmp(list->lines[i].name, name) == 0) return i;
    return -1;
}

/* ---- One line ---------------------------------------------------------------------- */

static int one_of(const char *const *names, int count, const char *word) {
    for (int i = 0; i < count; i++) if (strcmp(names[i], word) == 0) return i;
    return -1;
}

/* The next word goes to `word`. False if there is none, or it is too long (*at stays). */
static bool next_word(const char **at, char *word, size_t size) {
    const char *start = *at + strspn(*at, " \t");
    size_t length = strcspn(start, " \t\n");
    if (length == 0 || length >= size) return false;
    memcpy(word, start, length);
    word[length] = '\0';
    *at = start + length;
    return true;
}

/* Options may come more than once: `needs=a needs=b` is `needs=a,b`. */
static bool add_names(char *names, size_t size, const char *more) {
    size_t used = strlen(names);
    return *more && (size_t)snprintf(names + used, size - used, "%s%s", used ? "," : "", more) < size - used;
}

static const char *read_option(struct service_line *s, const char *word) {
    if (strncmp(word, "needs=", 6) == 0) return add_names(s->needs_names, sizeof(s->needs_names), word + 6) ? NULL : "bad needs=";
    if (strncmp(word, "after=", 6) == 0) return add_names(s->after_names, sizeof(s->after_names), word + 6) ? NULL : "bad after=";
    if (strncmp(word, "ready=", 6) == 0) {
        int ready = one_of(ready_names, 3, word + 6);
        if (ready < 0) return "not ready=start|tell|end";
        s->ready = (enum service_ready)ready;
        return NULL;
    }
    if (strncmp(word, "within=", 7) == 0) {
        char *end;
        long seconds = strtol(word + 7, &end, 10);
        if (end == word + 7 || *end || seconds < 1 || seconds > MOST_SECONDS) return "not within=1 to 3600";
        s->within = (int)seconds;
        return NULL;
    }
    return "an option that does not exist";
}

const char *service_list_add(struct service_list *list, const char *line) {
    static const char form[] = "not NAME = boot|desktop|manual [OPTIONS] PROGRAM";
    struct service_line s = { .within = READY_SECONDS };
    char word[128];
    const char *at = line + strspn(line, " \t\n");
    if (*at == '\0' || *at == '#') return NULL;

    size_t length = strcspn(at, " =\t\n");
    if (length == 0 || length >= sizeof(s.name) || memchr(at, ',', length)) return form;
    memcpy(s.name, at, length);
    at += length;
    at += strspn(at, " \t");
    if (*at++ != '=' || !next_word(&at, word, sizeof(word))) return form;
    int when = one_of(when_names, 3, word);
    if (when < 0) return form;
    s.when = (enum service_when)when;

    /* Options, up to the first word that cannot be one: the program. */
    for (;;) {
        const char *before = at;
        if (!next_word(&at, word, sizeof(word))) return at[strspn(at, " \t\n")] ? "a word is too long" : form;
        const char *equals = strchr(word, '=');
        if (equals == NULL || memchr(word, '/', (size_t)(equals - word))) {
            at = before + strspn(before, " \t");
            break;
        }
        const char *wrong = read_option(&s, word);
        if (wrong) return wrong;
    }
    length = strcspn(at, "\n");
    if (length >= sizeof(s.command)) return "the command is too long";
    memcpy(s.command, at, length);

    if (service_list_find(list, s.name) >= 0) return "there is one with this name already";
    if (list->count == MAX_SERVICES) return "too many services";
    list->lines[list->count++] = s;
    return NULL;
}

/* ---- The order ----------------------------------------------------------------------- */

static uint32_t bit(int i) {
    return 1u << i;
}

/* The services that `names` ("a,b") says. *missing: one of them does not exist. */
static uint32_t named(const struct service_list *list, const char *names, bool *missing) {
    char text[sizeof(list->lines[0].needs_names)], *next;
    uint32_t set = 0;
    snprintf(text, sizeof(text), "%s", names);
    for (char *name = strtok_r(text, ",", &next); name; name = strtok_r(NULL, ",", &next)) {
        int i = service_list_find(list, name);
        if (i < 0) *missing = true;
        else set |= bit(i);
    }
    return set;
}

void service_list_order(struct service_list *list, void (*complain)(const char *name, const char *what)) {
    struct service_line *lines = list->lines;
    int count = list->count;
    for (int i = 0; i < count; i++) {
        bool missing = false;
        lines[i].needs = lines[i].needs_all = named(list, lines[i].needs_names, &missing);
        lines[i].broken = missing;
        if (missing) complain(lines[i].name, "it needs a service that does not exist, so it cannot start");
    }
    for (int via = 0; via < count; via++) {
        for (int i = 0; i < count; i++) {
            if (lines[i].needs_all & bit(via)) lines[i].needs_all |= lines[via].needs_all;
        }
    }
    for (int i = 0; i < count; i++) {
        lines[i].before = lines[i].needs_all;
        if (!(lines[i].needs_all & bit(i))) continue;
        lines[i].broken = true;
        complain(lines[i].name, "what it needs, needs it too, so it cannot start");
    }
    /* `after` only asks: one that would close a circle is left out, and all still start. */
    for (int i = 0; i < count; i++) {
        bool missing = false;
        uint32_t after = named(list, lines[i].after_names, &missing);
        if (missing) complain(lines[i].name, "it comes after a service that does not exist");
        lines[i].after = 0;
        for (int first = 0; first < count; first++) {
            if (!(after & bit(first))) continue;
            if (first == i || (lines[first].before & bit(i))) {
                complain(lines[i].name, "it cannot come after one that comes after it");
                continue;
            }
            lines[i].after |= bit(first);
            uint32_t earlier = bit(first) | lines[first].before;
            for (int k = 0; k < count; k++) {
                if (k == i || (lines[k].before & bit(i))) lines[k].before |= earlier;
            }
        }
    }
}
