/* Image Viewer: a picture, and the others in its folder.
   `app run imageviewer [FILE]` */
#include "libc.h"
#include "canvas.h"
#include "dialog.h"
#include "files.h"
#include "font.h"
#include "theme.h"
#include "ui.h"

#define TOP_H   44                      /* the buttons */
#define LOW_H   26
#define PAD     8
#define ONE     1024                    /* a zoom of 1: a pixel for a pixel */
#define LEAST   (ONE / 32)
#define MOST    (ONE * 16)
#define STEP    80                      /* pixels, for an arrow */
#define CTRL(c) ((c) & 0x1F)

static struct ui ui;
static struct ui_widget back = UI_ICON_BUTTON_INIT("back", "Before"), forward = UI_ICON_BUTTON_INIT("forward", "Next");
static struct ui_widget open_one = UI_BUTTON_INIT("Open"), smaller = UI_BUTTON_INIT("−"), bigger = UI_BUTTON_INIT("+");
static struct ui_widget fit = UI_BUTTON_INIT("Fit"), real = UI_BUTTON_INIT("1:1"), turn = UI_BUTTON_INIT("Turn");
static struct ui_widget status = UI_LABEL_INIT("");
static void draw_picture(struct canvas *c, const struct ui_widget *w);
static struct ui_widget view = UI_DRAWING_INIT(draw_picture);

static struct canvas picture;           /* no pixels: there is none */
static struct canvas small;             /* it at the zoom, when that is less than 1 */
static char path[PATH_MAX], said[300];
static const char *problem = "Open a picture, or drop one here.";
static char **names;                    /* the pictures in the folder */
static int count, at = -1;
static int zoom = ONE;
static bool fits = true;                /* the zoom follows the window */
static int left, top;                   /* what part of it shows: from here */

static int width_now(void)  { return picture.pixels ? (int)((int64_t)picture.width * zoom / ONE) : 0; }
static int height_now(void) { return picture.pixels ? (int)((int64_t)picture.height * zoom / ONE) : 0; }

static int clamp(int value, int least, int most) {
    return value > most ? (most > least ? most : least) : value < least ? least : value;
}

static void draw_picture(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    canvas_round(c, 0, 0, w->w, w->h, 8, th->button, 255);
    canvas_round(c, 1, 1, w->w - 2, w->h - 2, 7, th->field, 255);
    struct canvas in = canvas_part(c, 2, 2, w->w - 4, w->h - 4);
    if (picture.pixels == NULL) {
        int size = th->text_size, wide = font_width(problem, size);
        font_draw_in(&in, wide < in.width ? (in.width - wide) / 2 : 0, in.height / 2 - size, in.width, problem, th->dim, size);
        return;
    }
    int wide = width_now(), high = height_now();
    int x = wide < in.width ? (in.width - wide) / 2 : -left, y = high < in.height ? (in.height - high) / 2 : -top;
    canvas_image(&in, x, y, wide, high, small.pixels ? &small : &picture);
}

static void say(void) {
    if (picture.pixels == NULL) said[0] = '\0';
    else {
        char place[40] = "";
        if (count > 1 && at >= 0) snprintf(place, sizeof(place), "   %d of %d", at + 1, count);
        snprintf(said, sizeof(said), "%.120s   %d x %d   %d%%%s", strrchr(path, '/') + 1, picture.width, picture.height,
                 (int)(((int64_t)zoom * 100 + ONE / 2) / ONE), place);
    }
    status.label = said;
}

/* Show it at this zoom. The point (x, y) of the view stays where it is. */
static void set_zoom(int new, int x, int y) {
    int room_w = view.w - 4, room_h = view.h - 4, was = zoom;
    if (picture.pixels && fits) {
        int64_t across = (int64_t)room_w * ONE / picture.width, down = (int64_t)room_h * ONE / picture.height;
        new = (int)(across < down ? across : down);
        if (new > ONE) new = ONE;               /* small ones stay small */
    }
    zoom = clamp(new, fits ? 1 : LEAST, MOST);
    if (picture.pixels && (width_now() < 1 || height_now() < 1)) zoom = ONE / (picture.width < picture.height ? picture.width : picture.height) + 1;
    left = clamp((int)((int64_t)(left + x) * zoom / was) - x, 0, width_now() - room_w);
    top = clamp((int)((int64_t)(top + y) * zoom / was) - y, 0, height_now() - room_h);
    if (small.width != width_now() || small.height != height_now() || zoom >= ONE) {
        free(small.pixels);
        small = (struct canvas){ 0 };
        if (picture.pixels && zoom < ONE) small = canvas_shrink(&picture, width_now(), height_now());
    }
    back.disabled = forward.disabled = count < 2;
    fit.disabled = real.disabled = turn.disabled = bigger.disabled = smaller.disabled = picture.pixels == NULL;
    say();
}

static void zoom_by(int steps, int x, int y) {
    if (picture.pixels == NULL) return;
    int new = zoom;
    for (; steps > 0; steps--) new = new * 5 / 4 + 1;
    for (; steps < 0; steps++) new = new * 4 / 5;
    if ((zoom < ONE && new > ONE) || (zoom > ONE && new < ONE)) new = ONE;      /* stop there on the way */
    fits = false;
    set_zoom(new, x, y);
}

static void show_picture(struct canvas new) {
    free(picture.pixels);
    free(small.pixels);
    small = (struct canvas){ 0 };
    picture = new;
    left = top = 0;
    fits = true;
    set_zoom(ONE, 0, 0);
}

/* ---- Files ------------------------------------------------------------------------------ */

static int by_name(const void *a, const void *b) {
    return strcasecmp(*(char *const *)a, *(char *const *)b);
}

static bool is_picture(const char *name) {
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".bmp") == 0;
}

/* The pictures beside `path`, which may have come or gone since. */
static void look_around(void) {
    char dir[PATH_MAX];
    const char *own = strrchr(path, '/') + 1;
    for (int i = 0; i < count; i++) free(names[i]);
    count = 0;
    at = -1;
    snprintf(dir, sizeof(dir), "%.*s", (int)(own - path), path);
    DIR *d = opendir(dir);
    if (d == NULL) return;
    for (struct dirent *e; (e = readdir(d)) != NULL; ) {
        if (!is_picture(e->d_name)) continue;
        char **more = realloc(names, ((size_t)count + 1) * sizeof(*names));
        if (more == NULL) break;
        names = more;
        if ((names[count] = strdup(e->d_name)) == NULL) break;
        count++;
    }
    closedir(d);
    qsort(names, (size_t)count, sizeof(*names), by_name);
    for (int i = 0; i < count; i++) if (strcmp(names[i], own) == 0) at = i;
}

static void load(const char *file) {
    static char text[300];
    struct canvas new = { 0 };
    char full[PATH_MAX], title[64];
    if (realpath(file, full) == NULL) snprintf(full, sizeof(full), "/%s", file + (*file == '/'));
    strcpy(path, full);
    look_around();
    const char *wrong = bmp_load(path, &new);
    if (wrong) {
        snprintf(text, sizeof(text), "%.200s: %s", strrchr(path, '/') + 1, wrong);
        problem = text;
        new = (struct canvas){ 0 };
    }
    snprintf(title, sizeof(title), "%.60s", strrchr(path, '/') + 1);
    window_title(ui.window, title);
    show_picture(new);
    ui_draw(&ui);
}

static void go_along(int way) {
    char dir[PATH_MAX], next[PATH_MAX];
    if (path[0] == '\0') return;
    int was = at;
    look_around();                              /* it may have been deleted */
    if (count == 0) return;
    if (at < 0) at = was < 0 ? 0 : was % count;
    else at = (at + way + count) % count;
    snprintf(dir, sizeof(dir), "%.*s", (int)(strrchr(path, '/') - path), path);
    if (files_join(next, dir[0] ? dir : "/", names[at])) load(next);
}

static void open_other(void) {
    char file[PATH_MAX];
    const char *home = getenv("HOME");
    snprintf(file, sizeof(file), "%s", path[0] ? path : access("/pictures", R_OK) == 0 ? "/pictures" : home ? home : "/");
    if (dialog_open_file(&ui, "Open a picture", file)) load(file);
}

static void dropped(void) {
    char *files = drag_take(ui.window, NULL);
    if (files) {
        files[strcspn(files, "\n")] = '\0';
        if (files[0]) load(files);
    }
    free(files);
}

/* A quarter turn, to the right. Only what is shown: the file stays. */
static void turn_it(void) {
    if (picture.pixels == NULL) return;
    int wide = picture.height, high = picture.width;
    struct canvas new = { malloc((size_t)wide * (size_t)high * 4), wide, high, wide };
    if (new.pixels == NULL) {
        dialog_message(&ui, "Not turned", strerror(ENOMEM));
        return;
    }
    for (int y = 0; y < high; y++) {
        for (int x = 0; x < wide; x++) {
            new.pixels[(size_t)y * (size_t)wide + (size_t)x] = picture.pixels[(size_t)(picture.height - 1 - x) * (size_t)picture.pitch + (size_t)y];
        }
    }
    show_picture(new);
}

/* ---- The window ------------------------------------------------------------------------------ */

static void place(void) {
    struct ui_widget *row[] = { &back, &forward, &open_one, &smaller, &bigger, &fit, &real, &turn };
    static const int widths[] = { 32, 32, 64, 32, 32, 48, 48, 60 };
    for (int i = 0, x = PAD; i < 8; x += widths[i++] + 6) ui_place(row[i], x, PAD, widths[i], 28);
    ui_place(&view, PAD, TOP_H, ui.width - 2 * PAD, ui.height - TOP_H - LOW_H);
    ui_place(&status, PAD + 4, ui.height - LOW_H + 2, ui.width - 2 * PAD - 8, LOW_H - 4);
    set_zoom(zoom, view.w / 2, view.h / 2);
}

static void move_by(int x, int y) {
    left += x;
    top += y;
    set_zoom(zoom, 0, 0);
}

/* False: it closes. */
static bool press_key(int key) {
    int x = view.w / 2, y = view.h / 2;
    bool wide = width_now() > view.w - 4;       /* then the arrows move it */
    if (key == CTRL('Q') || key == CTRL('W')) return false;
    if (key == CTRL('O')) open_other();
    else if (key == KEY_PAGE_DOWN || key == ' ' || (key == KEY_RIGHT && !wide)) go_along(1);
    else if (key == KEY_PAGE_UP || key == '\b' || (key == KEY_LEFT && !wide)) go_along(-1);
    else if (key == KEY_RIGHT) move_by(STEP, 0);
    else if (key == KEY_LEFT) move_by(-STEP, 0);
    else if (key == KEY_DOWN) move_by(0, STEP);
    else if (key == KEY_UP) move_by(0, -STEP);
    else if (key == '+' || key == '=') zoom_by(1, x, y);
    else if (key == '-') zoom_by(-1, x, y);
    else if (key == '0') {
        fits = true;
        set_zoom(zoom, 0, 0);
    } else if (key == '1') {
        fits = false;
        set_zoom(ONE, x, y);
    } else if (key == 'r') turn_it();
    else return true;
    ui_draw(&ui);
    return true;
}

int main(int argc, char **argv) {
    if (ui_open(&ui, "Image Viewer", 720, 540, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "imageviewer: no desktop\n");
        return 1;
    }
    struct ui_widget *all[] = { &view, &back, &forward, &open_one, &smaller, &bigger, &fit, &real, &turn, &status };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    view.drops = DRAG_FILES;
    place();
    ui_draw(&ui);
    if (argc > 1) load(argv[1]);
    for (bool on = true; on; ) {
        struct ui_action a = ui_wait(&ui, 60000);
        bool draw = true;
        if (a.kind == UI_CLOSED) on = false;
        else if (a.kind == UI_RESIZED) place();
        else if (a.kind == UI_CLICKED) {
            if (a.widget == &back) go_along(-1);
            if (a.widget == &forward) go_along(1);
            if (a.widget == &open_one) open_other();
            if (a.widget == &smaller) press_key('-');
            if (a.widget == &bigger) press_key('+');
            if (a.widget == &fit) press_key('0');
            if (a.widget == &real) press_key('1');
            if (a.widget == &turn) press_key('r');
            ui_focus(&ui, &view);
        } else if (a.kind == UI_PULLED) move_by(-a.x, -a.y);
        else if (a.kind == UI_WHEEL) zoom_by(-a.id, a.x, a.y);
        else if (a.kind == UI_DROPPED) dropped();
        else {
            draw = false;
            if (a.kind == UI_KEY) on = press_key(a.key);
        }
        if (on && draw) ui_draw(&ui);
    }
    ui_close(&ui);
    return 0;
}
