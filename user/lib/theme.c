#include "theme.h"
#include "libc.h"

static const struct theme light = {
    .face = 0xF1F5F9, .ink = 0x0F172A, .dim = 0x64748B, .edge = 0x94A3B8,
    .accent = 0x2563EB, .accent_ink = 0xFFFFFF, .button = 0xE2E8F0, .pressed = 0xCBD5E1, .field = 0xFFFFFF,
    .frame = 0x475569, .frame_ink = 0xFFFFFF, .close = 0xEF4444, .box = 0x64748B,
    .panel = 0x0F172A, .panel_ink = 0xFFFFFF, .panel_dim = 0x94A3B8, .panel_edge = 0x475569,
    .panel_low = 0x1E293B, .alert = 0xFCA5A5, .text_size = 13,
};
static const struct theme dark = {
    .face = 0x1E293B, .ink = 0xF1F5F9, .dim = 0x94A3B8, .edge = 0x64748B,
    .accent = 0x2563EB, .accent_ink = 0xFFFFFF, .button = 0x334155, .pressed = 0x475569, .field = 0x0F172A,
    .frame = 0x334155, .frame_ink = 0xFFFFFF, .close = 0xEF4444, .box = 0x64748B,
    .panel = 0x0F172A, .panel_ink = 0xFFFFFF, .panel_dim = 0x94A3B8, .panel_edge = 0x475569,
    .panel_low = 0x1E293B, .alert = 0xFCA5A5, .text_size = 13,
};

static struct theme now;

static bool set(const char *name, const char *value) {
    if (strcmp(name, "base") == 0) {
        bool is_dark = strcmp(value, "dark") == 0;
        if (!is_dark && strcmp(value, "light") != 0) return false;
        now = is_dark ? dark : light;
        return true;
    }
    char *end;
    if (strcmp(name, "text_size") == 0) {
        long size = strtol(value, &end, 10);
        if (*value == '\0' || *end != '\0' || size < 10 || size > 15) return false;
        now.text_size = (int)size;
        return true;
    }
    if (value[0] != '#' || strlen(value) != 7 || strspn(value + 1, "0123456789abcdefABCDEF") != 6) return false;
    uint32_t colour = (uint32_t)strtoul(value + 1, NULL, 16);
#define X(known) if (strcmp(name, #known) == 0) { now.known = colour; return true; }
    THEME_COLOURS(X)
#undef X
    return false;
}

static void read_theme(const char *path) {
    char line[128], name[32], value[32];
    FILE *f = fopen(path, "re");
    if (f == NULL) return;
    for (int number = 1; fgets(line, sizeof(line), f); number++) {
        const char *start = line + strspn(line, " \t\r\n");
        if (*start == '\0' || *start == '#') continue;
        if (sscanf(line, " %31[a-z_] = %31s", name, value) != 2 || !set(name, value)) {
            fprintf(stderr, "%s line %d: not a setting (see lib/theme.h)\n", path, number);
        }
    }
    fclose(f);
}

const struct theme *theme(void) {
    static bool ready;
    if (!ready) {
        char own[128];
        const char *home = getenv("HOME");
        ready = true;
        now = light;
        read_theme("/etc/theme");
        if (home && snprintf(own, sizeof(own), "%s/.theme", home) < (int)sizeof(own)) read_theme(own);
    }
    return &now;
}
