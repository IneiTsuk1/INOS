/* The details at the right of the window: what is chosen, or the folder that
   shows; and of a picture, the picture. */
#include "filemanager.h"
#include "canvas.h"
#include "font.h"
#include "icon.h"
#include "picture.h"
#include "theme.h"

#define LEFT       14
#define PICTURE_H  150
#define PICTURE_MOST (4 << 20)          /* bytes in a file: reading a larger one takes too long */

static void draw_pane(struct canvas *c, const struct ui_widget *w);

struct ui_widget pane = UI_DRAWING_INIT(draw_pane);

static struct { char name[256], what[3][48], path[PATH_MAX]; const char *icon; } about;
static const char *const what_names[] = { "Type", "Size", "Modified" };
static struct canvas picture;           /* or no pixels */
static char picture_of[PATH_MAX];       /* and what it was made from, */
static uint64_t picture_time;           /* as it was then */

static void find_picture(const char *path, const struct stat *st) {
    struct canvas whole = { 0 };
    if (strcmp(picture_of, path) == 0 && picture_time == (uint64_t)st->st_mtime) return;
    free(picture.pixels);
    picture = (struct canvas){ 0 };
    snprintf(picture_of, sizeof(picture_of), "%s", path);
    picture_time = (uint64_t)st->st_mtime;
    if (!S_ISREG(st->st_mode) || st->st_size > PICTURE_MOST || !picture_name(path) || picture_load(path, &whole) != NULL) return;
    int most_w = pane.w - 2 * LEFT, w = whole.width, h = whole.height;
    if (w > most_w) {
        h = h * most_w / w;
        w = most_w;
    }
    if (h > PICTURE_H) {
        w = w * PICTURE_H / h;
        h = PICTURE_H;
    }
    if (w == whole.width && h == whole.height) {
        picture = whole;
        return;
    }
    if (w > 0 && h > 0) picture = canvas_shrink(&whole, w, h);
    free(whole.pixels);
}

void pane_show(const char *path, const char *name, int chosen) {
    struct stat st;
    struct tm t;
    memset(&about, 0, sizeof(about));
    if (chosen > 1) {
        snprintf(about.name, sizeof(about.name), "%d items chosen", chosen);
        about.icon = "do-all";
        picture_of[0] = '\0';
        free(picture.pixels);
        picture = (struct canvas){ 0 };
        return;
    }
    if (stat(path, &st) < 0 && lstat(path, &st) < 0) return;
    snprintf(about.path, sizeof(about.path), "%s", path);
    snprintf(about.name, sizeof(about.name), "%s", name ? name : strrchr(path, '/') + 1);
    about.icon = icon_for_file(strrchr(path, '/') + 1, &st);
    kind_text(about.what[0], sizeof(about.what[0]), path, &st);
    if (!S_ISDIR(st.st_mode)) size_text(about.what[1], sizeof(about.what[1]), (uint64_t)st.st_size);
    time_t changed = (time_t)st.st_mtime;
    if (localtime_r(&changed, &t)) strftime(about.what[2], sizeof(about.what[2]), "%d/%m/%Y %H:%M", &t);
    find_picture(path, &st);
}

static void draw_pane(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    int room = w->w - 2 * LEFT, size = th->text_size, line = font_height(size) + 4, y = 16;
    canvas_round(c, 0, 0, w->w, w->h, 8, th->button, 255);
    canvas_round(c, 1, 1, w->w - 2, w->h - 2, 7, th->card, 255);
    if (about.icon == NULL) return;
    if (picture.pixels) {
        canvas_image(c, LEFT + (room - picture.width) / 2, y, picture.width, picture.height, &picture);
        y += picture.height + 14;
    } else {
        icon_draw(c, LEFT + (room - 48) / 2, y + 6, 48, about.icon);
        y += 72;
    }
    font_draw_in(c, LEFT, y, room, about.name, th->ink, size + 2);
    y += font_height(size + 2) + 12;
    if (about.path[0] == '\0') return;
    canvas_fill(c, LEFT, y, room, 1, th->pressed);
    y += 12;
    for (int i = 0; i < 3; i++) {
        if (about.what[i][0] == '\0') continue;
        font_draw_in(c, LEFT, y, 70, what_names[i], th->dim, size);
        font_draw_in(c, LEFT + 72, y, room - 72, about.what[i], th->ink, size);
        y += line + 4;
    }
    font_draw_in(c, LEFT, y, room, "Where", th->dim, size);
    y += line;
    for (const char *p = about.path; *p && y + line < w->h; y += line) {        /* over as many lines as it takes */
        size_t n = font_fit(p, strlen(p), room, size);
        if (n == 0) break;
        font_draw_part(c, LEFT, y, p, n, th->ink, size);
        p += n;
    }
}
