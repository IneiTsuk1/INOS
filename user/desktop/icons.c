/* Icons, from /icons: NAME-16.bmp and NAME-32.bmp. Programs give a name, not
   a picture (window_icon), so there is nothing of theirs to check but that. */
#include "desktop.h"

#define MAX_ICONS 48

struct icon {
    char name[ICON_NAME];
    struct canvas small, large;     /* no pixels: there is no such file */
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

/* Each is looked for once, also when it is not there. */
static const struct icon *find(const char *name) {
    for (int i = 0; i < count; i++) if (strcmp(icons[i].name, name) == 0) return &icons[i];
    if (count == MAX_ICONS || *name == '\0') return NULL;
    for (const char *p = name; *p; p++) if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') return NULL;
    struct icon *made = &icons[count++];
    snprintf(made->name, sizeof(made->name), "%s", name);
    made->small = load(name, 16);
    made->large = load(name, 32);
    return made;
}

void draw_icon(struct canvas *on, int x, int y, int size, const char *name) {
    const struct icon *icon = find(name);
    if (icon == NULL || icon->small.pixels == NULL || icon->large.pixels == NULL) icon = find("program");
    const struct canvas *c = icon == NULL ? NULL : size == 16 ? &icon->small : &icon->large;
    if (c && c->pixels) canvas_image(on, x, y, size, size, c);
}
