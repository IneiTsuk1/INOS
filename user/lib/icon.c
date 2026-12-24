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

/* Smaller, each pixel the mean of those it covers: an app has one picture
   for every size. */
static struct canvas shrink(const struct canvas *from, int size) {
    struct canvas c = { malloc((size_t)(size * size) * 4), size, size, size };
    if (c.pixels == NULL) return (struct canvas){ 0 };
    for (int i = 0; i < size * size; i++) {
        int x0 = i % size * from->width / size, x1 = (i % size + 1) * from->width / size;
        int y0 = i / size * from->height / size, y1 = (i / size + 1) * from->height / size;
        uint64_t red = 0, green = 0, blue = 0, alpha = 0, count = 0;
        if (x1 == x0) x1++;                     /* it is smaller than `size` */
        if (y1 == y0) y1++;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++, count++) {
                uint32_t p = from->pixels[y * from->pitch + x], a = p >> 24;
                red += (p >> 16 & 255) * a;
                green += (p >> 8 & 255) * a;
                blue += (p & 255) * a;
                alpha += a;
            }
        }
        c.pixels[i] = alpha == 0 ? 0 : (uint32_t)(alpha / count) << 24 | (uint32_t)(red / alpha) << 16 |
                                       (uint32_t)(green / alpha) << 8 | (uint32_t)(blue / alpha);
    }
    return c;
}

static void load_app(struct icon *icon) {
    struct app_info app;
    struct canvas picture;
    if (!apps_find(icon->name, &app) || app.icon[0] == '\0' || bmp_load(app.icon, &picture)) return;
    for (int i = 0; i < SIZES; i++) icon->sizes[i] = shrink(&picture, sizes[i]);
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
