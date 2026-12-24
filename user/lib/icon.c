/* See icon.h. */
#include "icon.h"
#include "apps.h"
#include "libc.h"

#define MAX_ICONS 96
#define ICON_NAME 32
#define SIZES     3

static const int sizes[SIZES] = { 16, 32, 48 };

struct icon {
    char name[ICON_NAME];
    struct canvas sizes[SIZES];     /* no pixels: there is no such file */
};
static struct icon icons[MAX_ICONS];
static int count;

static struct canvas load(const char *name, int size) {
    char path[ICON_NAME + 24];
    struct canvas c;
    snprintf(path, sizeof(path), "/icons/%s-%d.bmp", name, size);
    if (bmp_load(path, &c)) return (struct canvas){ 0 };
    if (c.width == size && c.height == size) return c;
    free(c.pixels);
    return (struct canvas){ 0 };
}

static void load_app(struct icon *icon) {
    struct app_info app;
    struct canvas picture;
    if (!apps_find(icon->name, &app) || app.icon[0] == '\0' || bmp_load(app.icon, &picture)) return;
    for (int i = 0; i < SIZES; i++) icon->sizes[i] = canvas_shrink(&picture, sizes[i], sizes[i]);
    free(picture.pixels);
}

/* Each is looked for once, also when it is not there. */
static const struct icon *find(const char *name) {
    for (int i = 0; i < count; i++) if (strcmp(icons[i].name, name) == 0) return &icons[i];
    if (count == MAX_ICONS || *name == '\0') return NULL;
    for (const char *p = name; *p; p++) if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') return NULL;
    struct icon *made = &icons[count++];
    snprintf(made->name, sizeof(made->name), "%s", name);
    for (int i = 0; i < SIZES; i++) made->sizes[i] = load(name, sizes[i]);
    if (made->sizes[0].pixels == NULL) load_app(made);
    return made;
}

void icon_draw(struct canvas *on, int x, int y, int size, const char *name) {
    int which = size <= 16 ? 0 : size <= 32 ? 1 : 2;
    const struct icon *icon = find(name);
    if (icon == NULL || icon->sizes[which].pixels == NULL) icon = find("program");
    if (icon && icon->sizes[which].pixels) canvas_image(on, x, y, size, size, &icon->sizes[which]);
}

bool icon_known(const char *name) {
    const struct icon *icon = find(name);
    return icon && icon->sizes[0].pixels;
}

const char *icon_for_file(const char *name, const struct stat *st) {
    static const struct { const char *end, *icon; } kinds[] = {
        { ".bmp", "file-picture" }, { ".png", "file-picture" }, { ".wav", "file-sound" }, { ".app", "file-app" }, { ".txt", "file-text" },
        { ".md", "file-text" }, { ".html", "file-text" }, { ".htm", "file-text" }, { ".css", "file-text" }, { ".c", "file-text" },
        { ".h", "file-text" }, { ".sh", "file-text" }, { ".lua", "file-text" }, { ".conf", "file-text" },
    };
    static const struct { const char *name, *icon; } folders[] = {
        { "Documents", "folder-documents" }, { "Downloads", "folder-downloads" }, { "Music", "folder-music" },
        { "Pictures", "folder-pictures" }, { "pictures", "folder-pictures" }, { "sounds", "folder-music" },
    };
    if (S_ISDIR(st->st_mode)) {
        for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) if (strcmp(name, folders[i].name) == 0) return folders[i].icon;
        return "folder";
    }
    const char *dot = strrchr(name, '.');
    for (size_t i = 0; dot && i < sizeof(kinds) / sizeof(kinds[0]); i++) if (strcasecmp(dot, kinds[i].end) == 0) return kinds[i].icon;
    return st->st_mode & 0111 ? "program" : "file";
}
