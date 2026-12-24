/* The picture behind everything. Unless the user chose one, it goes with the
   time of day: night, the aurora at dawn and dusk, and day, and from one to
   the next in small steps. */
#include "desktop.h"
#include "settings.h"

#define PICTURES "/pictures/wallpapers/"
#define STEPS    12                 /* from one picture to the next */

/* From this minute of the day on this picture, up to the next line, on the
   way to that one's. */
static const struct { int minute; const char *picture; } day[] = {
    { 0, "night" }, { 330, "night" }, { 420, "aurora" }, { 570, "day" }, { 990, "day" }, { 1110, "aurora" },
    { 1230, "aurora" }, { 1350, "night" }, { 1440, "night" },
};

static char setting[PATH_MAX];      /* a picture, or "dynamic" */
static bool by_clock;
static int shown_line = -1, shown_step;

/* Where in the day we are. */
static void look_at_clock(int *line, int *step) {
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    int minute = t.tm_hour * 60 + t.tm_min, i = 0;
    while (minute >= day[i + 1].minute) i++;
    bool same = strcmp(day[i].picture, day[i + 1].picture) == 0;
    *line = i;
    *step = same ? 0 : (minute - day[i].minute) * STEPS / (day[i + 1].minute - day[i].minute);
}

/* As large as it takes to fill the canvas: what is too much hangs over. */
static bool draw_picture(struct canvas *on, const char *path) {
    struct canvas picture;
    const char *problem = bmp_load(path, &picture);
    if (problem) {
        show_notice("%s: %s", path, problem);
        return false;
    }
    int w = on->width, h = (int)((int64_t)w * picture.height / picture.width);
    if (h < on->height) {
        h = on->height;
        w = (int)((int64_t)h * picture.width / picture.height);
    }
    canvas_photo(on, (on->width - w) / 2, (on->height - h) / 2, w, h, &picture);
    free(picture.pixels);
    return true;
}

static void draw_named(struct canvas *on, const char *name) {
    char path[64];
    snprintf(path, sizeof(path), PICTURES "%s.bmp", name);
    draw_picture(on, path);
}

void wallpaper_draw(struct canvas *on) {
    for (int y = 0; y < on->height; y++) {      /* instead of a picture that is not there */
        int t = y * 255 / on->height;
        canvas_fill(on, 0, y, on->width, 1, RGB(20 + t / 4, 30 + t / 5, 70 + t / 3));
    }
    setting_get(DESKTOP_FILE, "wallpaper", setting, sizeof(setting));
    by_clock = setting[0] == '\0' || strcmp(setting, "dynamic") == 0 || !draw_picture(on, setting);
    if (!by_clock) return;
    look_at_clock(&shown_line, &shown_step);
    draw_named(on, day[shown_line].picture);
    if (shown_step == 0) return;
    struct canvas next = { malloc((size_t)on->width * (size_t)on->height * 4), on->width, on->height, on->width };
    if (next.pixels == NULL) return;
    canvas_blit(&next, 0, 0, on);               /* stays if the picture is not there */
    draw_named(&next, day[shown_line + 1].picture);
    canvas_mix(on, &next, shown_step * 255 / STEPS);
    free(next.pixels);
}

bool wallpaper_setting_changed(void) {
    char now[PATH_MAX];
    setting_get(DESKTOP_FILE, "wallpaper", now, sizeof(now));
    return strcmp(now, setting) != 0;
}

bool wallpaper_is_old(void) {
    int line, step;
    if (!by_clock) return false;
    look_at_clock(&line, &step);
    return step != shown_step || strcmp(day[line].picture, day[shown_line].picture) != 0;
}
