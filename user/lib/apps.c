#include "apps.h"
#include "libc.h"

/* `text` without the spaces around it. */
static char *trim(char *text) {
    while (*text && isspace((unsigned char)*text)) text++;
    size_t n = strlen(text);
    while (n > 0 && isspace((unsigned char)text[n - 1])) text[--n] = '\0';
    return text;
}

static bool parse(char *line, struct app *out) {
    char *equals = strchr(line, '='), path[64];
    if (line[0] == '#' || equals == NULL) return false;
    *equals = '\0';
    char *label = trim(line), *program = trim(equals + 1), *arguments = program + strcspn(program, " \t");
    if (*arguments) *arguments++ = '\0';
    arguments = trim(arguments);
    if (*label == '\0' || *program == '\0') return false;
    if (snprintf(path, sizeof(path), "%s%s", strchr(program, '/') ? "" : "/bin/", program) >= (int)sizeof(path) ||
        snprintf(out->label, sizeof(out->label), "%s", label) >= (int)sizeof(out->label) ||
        snprintf(out->icon, sizeof(out->icon), "%s", strrchr(path, '/') + 1) >= (int)sizeof(out->icon) ||
        snprintf(out->command, sizeof(out->command), "%s%s%s", path, *arguments ? " " : "", arguments) >=
            (int)sizeof(out->command)) return false;
    return access(path, X_OK) == 0;
}

int apps_load(const char *file, struct app *apps, int most) {
    char line[256];
    int count = 0;
    FILE *f = fopen(file, "re");
    while (f && count < most && fgets(line, sizeof(line), f)) if (parse(line, &apps[count])) count++;
    if (f) fclose(f);
    return count;
}
