#include "theme.h"
#include "libc.h"

/* Aurora: Midnight 101827, Frost EDF2FA, Aurora Blue 478BDE, Ice A9DDF5. */
static const struct theme light = {
    .face = 0xEDF2FA, .ink = 0x101827, .dim = 0x5B6B85, .edge = 0xA9B8CF,
    .accent = 0x478BDE, .accent_ink = 0x101827, .button = 0xDFE8F5, .pressed = 0xC7D8F0, .card = 0xF9FBFE, .field = 0xFFFFFF,
    .title = 0xEDF2FA, .title_ink = 0x101827, .frame = 0xDCE4F0, .frame_ink = 0x5B6B85,
    .close = 0xE5484D, .box = 0xC3D0E4,
    .panel = 0x101827, .panel_ink = 0xEDF2FA, .panel_dim = 0xA3B4CF, .panel_edge = 0xA9DDF5,
    .panel_low = 0x1B2740, .alert = 0xF9A8B0, .text_size = 13,
};
static const struct theme dark = {
    .face = 0x182236, .ink = 0xEDF2FA, .dim = 0x9DAEC9, .edge = 0x43536F,
    .accent = 0x478BDE, .accent_ink = 0x101827, .button = 0x26334C, .pressed = 0x35466A, .card = 0x202C45, .field = 0x101827,
    .title = 0x202C45, .title_ink = 0xEDF2FA, .frame = 0x141D2F, .frame_ink = 0x9DAEC9,
    .close = 0xE5484D, .box = 0x3D4F74,
    .panel = 0x101827, .panel_ink = 0xEDF2FA, .panel_dim = 0xA3B4CF, .panel_edge = 0xA9DDF5,
    .panel_low = 0x1B2740, .alert = 0xF9A8B0, .text_size = 13,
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

static bool ready;

void theme_reload(void) {
    ready = false;
}

const struct theme *theme(void) {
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
