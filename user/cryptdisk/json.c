#include "json.h"
#include "libc.h"

static const char *skip_space(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

/* What follows a value, or NULL if it is no value. */
static const char *skip(const char *p, int depth) {
    p = skip_space(p);
    if (*p == '"') {
        for (p++; *p != '"'; p++) {
            if ((unsigned char)*p < ' ') return NULL;           /* the end of the text, too */
            if (*p == '\\' && *++p == '\0') return NULL;
        }
        return p + 1;
    }
    if (*p == '{' || *p == '[') {
        char end = *p == '{' ? '}' : ']';
        if (depth == 0) return NULL;
        p = skip_space(p + 1);
        if (*p == end) return p + 1;
        for (;;) {
            if (end == '}') {
                if (*p != '"' || (p = skip(p, 0)) == NULL) return NULL;
                p = skip_space(p);
                if (*p++ != ':') return NULL;
            }
            if ((p = skip(p, depth - 1)) == NULL) return NULL;
            p = skip_space(p);
            if (*p == end) return p + 1;
            if (*p++ != ',') return NULL;
            p = skip_space(p);
        }
    }
    static const char *const words[] = { "true", "false", "null" };
    for (int i = 0; i < 3; i++) if (strncmp(p, words[i], strlen(words[i])) == 0) return p + strlen(words[i]);
    const char *start = p;
    while (isdigit((unsigned char)*p) || (*p && strchr("+-.eE", *p))) p++;
    return p > start ? p : NULL;
}

#define DEEPEST 16

bool json_check(const char *text) {
    const char *end = skip(text, DEEPEST);
    return end && *skip_space(end) == '\0';
}

const char *json_next(const char *whole, const char *at, char *name, size_t size) {
    whole = skip_space(whole);
    if (*whole != '{' && *whole != '[') return NULL;
    const char *p = skip_space(at ? skip(at, DEEPEST) : whole + 1);
    if (at && *p == ',') p = skip_space(p + 1);
    else if (at) return NULL;
    if (*p == '}' || *p == ']') return NULL;
    if (*whole == '{') {
        if (name && !json_text(p, name, size)) name[0] = '\0';
        p = skip_space(skip(p, 0));
        p++;                                                    /* the : */
    }
    return skip_space(p);
}

const char *json_get(const char *object, const char *name) {
    char here[40];
    if (object == NULL || *skip_space(object) != '{') return NULL;
    for (const char *v = NULL; (v = json_next(object, v, here, sizeof(here))) != NULL; ) {
        if (strcmp(here, name) == 0) return v;
    }
    return NULL;
}

bool json_text(const char *value, char *out, size_t size) {
    if (value == NULL || *value != '"') return false;
    size_t n = 0;
    for (value++; *value != '"'; value++) {
        if (*value == '\\' || *value == '\0' || n + 1 >= size) return false;
        out[n++] = *value;
    }
    out[n] = '\0';
    return true;
}

bool json_number(const char *value, uint64_t *out) {
    if (value == NULL) return false;
    bool quoted = *value == '"';
    uint64_t n = 0;
    const char *p = value + quoted;
    if (!isdigit((unsigned char)*p)) return false;
    for (; isdigit((unsigned char)*p); p++) {
        if (n > (UINT64_MAX - 9) / 10) return false;
        n = n * 10 + (uint64_t)(*p - '0');
    }
    *out = n;
    return quoted ? *p == '"' : *p == '\0' || strchr(",]} \t\r\n", *p) != NULL;
}
