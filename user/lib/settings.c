/* See settings.h. */
#include "settings.h"
#include "display_protocol.h"
#include "libc.h"

static bool own_path(const char *file, const char *more, char *out, size_t size) {
    const char *home = getenv("HOME");
    if (home && snprintf(out, size, "%s/%s%s", home, file, more) < (int)size) return true;
    errno = home ? ENAMETOOLONG : ENOENT;
    return false;
}

/* Does this line set `name`? Then its value, without spaces around it. */
static bool line_sets(const char *line, const char *name, char *out, size_t size) {
    size_t n = strlen(name);
    line += strspn(line, " \t");
    if (strncmp(line, name, n) != 0) return false;
    line += n;
    line += strspn(line, " \t");
    if (*line++ != '=') return false;
    line += strspn(line, " \t");
    n = strcspn(line, "\r\n");
    while (n > 0 && isspace((unsigned char)line[n - 1])) n--;
    if (out) snprintf(out, size, "%.*s", (int)n, line);
    return true;
}

static bool look_in(const char *path, const char *name, char *out, size_t size) {
    char line[256];
    bool found = false;
    FILE *f = fopen(path, "re");
    if (f == NULL) return false;
    while (fgets(line, sizeof(line), f)) found |= line_sets(line, name, out, size);     /* the last one counts */
    fclose(f);
    return found;
}

bool setting_get(const char *file, const char *name, char *out, size_t size) {
    char path[PATH_MAX];
    out[0] = '\0';
    if (own_path(file, "", path, sizeof(path)) && look_in(path, name, out, size)) return true;
    snprintf(path, sizeof(path), "/etc/%s", file + 1);
    return look_in(path, name, out, size);
}

bool setting_is_on(const char *file, const char *name, bool otherwise) {
    char value[8];
    return setting_get(file, name, value, sizeof(value)) ? strcmp(value, "on") == 0 : otherwise;
}

/* A new file takes the old one's place at once: nobody reads half of one. */
int setting_set(const char *file, const char *name, const char *value) {
    char path[PATH_MAX], fresh[PATH_MAX], line[256];
    if (!own_path(file, "", path, sizeof(path)) || !own_path(file, ".new", fresh, sizeof(fresh))) return -1;
    FILE *to = fopen(fresh, "we");
    if (to == NULL) return -1;
    FILE *from = fopen(path, "re");
    bool first = strcmp(name, "base") == 0;     /* it sets every colour, so it goes before them */
    bool written = value == NULL;
    if (first && !written) {
        fprintf(to, "%s = %s\n", name, value);
        written = true;
    }
    while (from && fgets(line, sizeof(line), from)) {
        if (!line_sets(line, name, NULL, 0)) {
            fputs(line, to);
            if (strchr(line, '\n') == NULL && feof(from)) fputc('\n', to);
        } else if (!written) {
            fprintf(to, "%s = %s\n", name, value);
            written = true;
        }
    }
    if (!written) fprintf(to, "%s = %s\n", name, value);
    if (from) fclose(from);
    bool ok = !ferror(to);
    if (fclose(to) != 0) ok = false;
    if (ok && rename(fresh, path) == 0) return 0;
    int error = errno;
    unlink(fresh);
    errno = error;
    return -1;
}

int settings_changed(void) {
    struct display_message m = { .type = DISPLAY_SETTINGS };
    return desktop_ask(&m);
}

/* ---- An app's own ---- */

static int app_setting(int what, const char *name, const char *value, char *out, size_t size) {
    struct display_message m = { .type = DISPLAY_SETTING, .version = DISPLAY_VERSION, .key = what };
    if (strlen(name) >= SETTING_VALUE_AT || strlen(value) >= APP_SETTING_MAX) {
        errno = EINVAL;
        return -1;
    }
    strcpy(m.text, name);
    strcpy(m.text + SETTING_VALUE_AT, value);
    if (desktop_ask(&m) < 0) return -1;
    if (out) snprintf(out, size, "%.*s", APP_SETTING_MAX - 1, m.text + SETTING_VALUE_AT);
    return 0;
}

bool app_setting_get(const char *name, char *out, size_t size) {
    out[0] = '\0';
    return app_setting(SETTING_GET, name, "", out, size) == 0;
}

int app_setting_set(const char *name, const char *value) {
    return app_setting(value ? SETTING_SET : SETTING_REMOVE, name, value ? value : "", NULL, 0);
}
