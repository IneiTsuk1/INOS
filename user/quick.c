/* quick: quick settings, at the top right. Dark colours, quiet and
   animations on or off, the volume, the network's address, and the
   notifications. The button at the right of the bar opens it, and so does
   Windows+A. The mouse, or Tab and the arrows with Enter; Esc closes. The
   desktop starts it (user/desktop/shell.c), and puts glass under it. */
#include "libc.h"
#include "font.h"
#include "icon.h"
#include "notice.h"
#include "panel.h"
#include "settings.h"
#include "theme.h"

#define W        340
#define PAD      14
#define INNER    (W - 2 * PAD)
#define TILES    3
#define TILE_GAP 8
#define TILE_W   ((INNER - (TILES - 1) * TILE_GAP) / TILES)
#define TILE_H   60
#define VOLUME_Y (PAD + TILE_H + 10)
#define ROW_H    30
#define NET_Y    (VOLUME_Y + ROW_H)
#define NEWS_Y   (NET_Y + ROW_H + 10)       /* "Notifications" */
#define LIST_Y   (NEWS_Y + ROW_H)
#define BUTTON_H 32
#define MOST     5                          /* notifications that show */
#define TRACK_X  (PAD + 28)
#define TRACK_W  (INNER - 28 - 42)

/* What can be pressed: the tiles, then these, then the notifications. */
enum { DARK, QUIET, MOTION, VOLUME, CLEAR, SETTINGS, NOTICE };

static const struct { const char *label, *icon; } tiles[TILES] = {
    { "Dark", "moon" }, { "Quiet", "quiet" }, { "Animations", "motion" },
};

static int panel, height;
static struct canvas canvas;
static struct display_message notices[MOST];
static int notice_count, all_count;
static bool on[TILES];
static int volume;                          /* -1: there is no sound card */
static char address[20];
static int at = -1;                         /* what the pointer or the keys are on */
static bool sliding;

/* ---- Looking ------------------------------------------------------------------------- */

static void keep_notice(const struct display_message *m, void *context) {
    (void)context;
    if (notice_count < MOST) notices[notice_count++] = *m;
    all_count++;
}

static void look(void) {
    struct display_message m = { .type = DISPLAY_NOTICES };
    char line[80], value[16];
    notice_count = all_count = 0;
    panel_ask(panel, &m, keep_notice, NULL);
    on[DARK] = setting_get(THEME_FILE, "base", value, sizeof(value)) && strcmp(value, "dark") == 0;
    on[QUIET] = setting_is_on(DESKTOP_FILE, "quiet", false);
    on[MOTION] = setting_is_on(DESKTOP_FILE, "animations", true);
    if (!sliding) volume = volume_get();
    address[0] = '\0';
    FILE *f = fopen("/proc/net", "re");
    if (f && fgets(line, sizeof(line), f)) sscanf(line, "Address: %19s", address);
    if (f) fclose(f);
}

/* ---- Where things are ----------------------------------------------------------------- */

static int list_height(void) {
    return notice_count ? notice_count * NOTICE_H : ROW_H;
}

static int height_now(void) {
    return LIST_Y + list_height() + 6 + BUTTON_H + PAD;
}

static bool usable(int i) {
    if (i == VOLUME) return volume >= 0;
    if (i == CLEAR) return notice_count > 0;
    return i >= 0 && i < NOTICE + notice_count;
}

static int thing_at(int x, int y) {
    int found = -1;
    if (x < PAD || x >= W - PAD) return -1;
    if (y >= PAD && y < PAD + TILE_H) found = (x - PAD) / (TILE_W + TILE_GAP);
    else if (y >= VOLUME_Y && y < VOLUME_Y + ROW_H) found = VOLUME;
    else if (y >= NEWS_Y && y < LIST_Y && x >= W - PAD - 56) found = CLEAR;
    else if (y >= LIST_Y && y < LIST_Y + notice_count * NOTICE_H) found = NOTICE + (y - LIST_Y) / NOTICE_H;
    else if (y >= height - PAD - BUTTON_H && y < height - PAD) found = SETTINGS;
    return usable(found) && (found >= VOLUME || found < TILES) ? found : -1;
}

/* ---- Drawing --------------------------------------------------------------------------- */

static void write_text(int x, int y, int h, int most, const char *s, uint32_t colour) {
    int size = theme()->text_size;
    font_draw_in(&canvas, x, y + (h - font_height(size)) / 2, most, s, colour, size);
}

static void draw_tiles(void) {
    const struct theme *th = theme();
    for (int i = 0; i < TILES; i++) {
        int x = PAD + i * (TILE_W + TILE_GAP);
        canvas_round(&canvas, x, PAD, TILE_W, TILE_H, 12, on[i] ? th->accent : th->panel_edge, on[i] ? 255 : at == i ? 70 : 34);
        if (on[i] && at == i) canvas_round(&canvas, x, PAD, TILE_W, TILE_H, 12, th->panel_ink, 40);
        if (on[i]) canvas_round(&canvas, x + 6, PAD + 5, 24, 24, 12, th->accent_ink, 255);
        icon_draw(&canvas, x + 10, PAD + 9, 16, tiles[i].icon);
        write_text(x + 10, PAD + 31, 22, TILE_W - 14, tiles[i].label, on[i] ? th->accent_ink : th->panel_ink);
    }
}

static void draw_volume(void) {
    const struct theme *th = theme();
    char text[8];
    icon_draw(&canvas, PAD + 2, VOLUME_Y + (ROW_H - 16) / 2, 16, volume > 0 ? "sound" : "sound-off");
    if (volume < 0) {
        write_text(TRACK_X, VOLUME_Y, ROW_H, INNER - 28, "There is no sound card", th->panel_dim);
        return;
    }
    int middle = VOLUME_Y + ROW_H / 2, knob = TRACK_X + 8 + (TRACK_W - 16) * volume / 100;
    canvas_round(&canvas, TRACK_X, middle - 3, TRACK_W, 6, 3, th->panel_edge, 60);
    canvas_round(&canvas, TRACK_X, middle - 3, knob - TRACK_X, 6, 3, th->accent, 255);
    canvas_round(&canvas, knob - 8, middle - 8, 16, 16, 8, th->panel_ink, 255);
    if (at == VOLUME) canvas_round(&canvas, knob - 4, middle - 4, 8, 8, 4, th->accent, 255);
    snprintf(text, sizeof(text), "%d%%", volume);
    write_text(W - PAD - font_width(text, th->text_size), VOLUME_Y, ROW_H, 42, text, th->panel_dim);
}

static void draw(void) {
    const struct theme *th = theme();
    if (height != height_now()) {               /* the list grew or shrank */
        int now = height_now();
        if (window_resize(panel, W, now) == 0) {
            window_unmap(canvas.pixels, W, height);
            height = now;
            canvas = (struct canvas){ window_map(panel, W, height), W, height, W };
        }
    }
    canvas_clear(&canvas, 0, 0, W, height);
    draw_tiles();
    draw_volume();
    const char *where = address[0] ? address : "Not connected";
    icon_draw(&canvas, PAD + 2, NET_Y + (ROW_H - 16) / 2, 16, "network");
    write_text(TRACK_X, NET_Y, ROW_H, 100, "Network", th->panel_ink);
    write_text(W - PAD - font_width(where, th->text_size), NET_Y, ROW_H, INNER, where, th->panel_dim);
    canvas_fill_alpha(&canvas, PAD, NEWS_Y - 6, INNER, 1, th->panel_edge, 50);
    write_text(PAD + 2, NEWS_Y, ROW_H, INNER, "Notifications", th->panel_ink);
    if (notice_count) {
        if (at == CLEAR) canvas_round(&canvas, W - PAD - 56, NEWS_Y + 3, 56, ROW_H - 6, 8, th->panel_edge, 60);
        write_text(W - PAD - 28 - font_width("Clear", th->text_size) / 2, NEWS_Y, ROW_H, 60, "Clear", th->panel_dim);
    } else {
        write_text(PAD + 2, LIST_Y, ROW_H, INNER, "There is nothing new.", th->panel_dim);
    }
    for (int i = 0; i < notice_count; i++) {
        notice_draw(&canvas, PAD, LIST_Y + i * NOTICE_H, INNER, &notices[i], at == NOTICE + i);
    }
    int y = height - PAD - BUTTON_H;
    canvas_round(&canvas, PAD, y, INNER, BUTTON_H, 10, th->panel_edge, at == SETTINGS ? 70 : 34);
    icon_draw(&canvas, PAD + 10, y + (BUTTON_H - 16) / 2, 16, "settings");
    write_text(PAD + 36, y, BUTTON_H, INNER, "All settings", th->panel_ink);
    window_update(panel, 0, 0, W, height);
}

/* ---- Doing ------------------------------------------------------------------------------- */

static void toggle(int tile) {
    static const char *const names[TILES] = { "base", "quiet", "animations" };
    bool now = !on[tile];
    int result = tile == DARK ? setting_set(THEME_FILE, names[tile], now ? "dark" : "light")
                              : setting_set(DESKTOP_FILE, names[tile], now ? "on" : "off");
    if (result < 0) notify("Settings", "They cannot be saved in your home directory.", "settings");
    else settings_changed();                    /* EVENT_THEME comes back: then we look again */
}

static void set_volume(int now) {
    volume = now < 0 ? 0 : now > 100 ? 100 : now;
    volume_set(volume);
}

static void save_volume(void) {
    char text[8];
    snprintf(text, sizeof(text), "%d", volume);
    setting_set(DESKTOP_FILE, "volume", text);
    settings_changed();                         /* the bar shows it too */
}

static void press(int i) {
    struct display_message m = { .type = DISPLAY_DISMISS };
    if (i >= 0 && i < TILES) toggle(i);
    if (i == CLEAR) panel_ask(panel, &m, NULL, NULL);
    if (i == SETTINGS) {
        m = (struct display_message){ .type = DISPLAY_START, .text = "/bin/settings" };
        panel_ask(panel, &m, NULL, NULL);
    }
    if (i >= NOTICE && usable(i)) {
        m.id = notices[i - NOTICE].id;
        m.key = 1;
        panel_ask(panel, &m, NULL, NULL);
    }
}

static void press_key(int key) {
    int step = key == '\t' || key == KEY_DOWN ? 1 : key == KEY_UP ? -1 : 0, things = NOTICE + notice_count;
    if (key == 27) {
        struct display_message m = { .type = DISPLAY_SHOW, .id = PANEL_QUICK, .key = 0 };
        panel_ask(panel, &m, NULL, NULL);
    } else if (at == VOLUME && (key == KEY_LEFT || key == KEY_RIGHT)) {
        set_volume(volume + (key == KEY_LEFT ? -5 : 5));
        save_volume();
    } else if (key == KEY_LEFT || key == KEY_RIGHT) {
        step = key == KEY_LEFT ? -1 : 1;
    } else if (key == '\n' || key == ' ') {
        press(at);
    }
    if (step == 0) return;
    if (at < 0 && step < 0) at = 0;
    do at = (at + step + things) % things; while (!usable(at));
}

int main(void) {
    panel = panel_open(PANEL_QUICK, W, height = height_now(), 0);
    if (panel < 0) {
        fprintf(stderr, "quick: the desktop starts this (%s)\n", strerror(errno));
        return 1;
    }
    canvas = (struct canvas){ window_map(panel, W, height), W, height, W };
    canvas_keep_alpha();
    char saved[8];
    if (setting_get(DESKTOP_FILE, "volume", saved, sizeof(saved))) volume_set(atoi(saved));
    look();
    draw();
    for (int held = 0;;) {
        struct window_event e;
        int got = window_event(panel, &e, 60000);
        if (got < 0) return 1;
        if (got == 0) {                         /* the ages of the notifications */
            look();
            draw();
            continue;
        }
        if (e.type == EVENT_CLOSE) return 0;
        if (e.type == EVENT_FOCUS) {
            held = 0;                           /* nobody tells us when that button is let go */
            sliding = false;
            at = -1;
        }
        if (e.type == EVENT_FOCUS || e.type == EVENT_THEME || e.type == PANEL_CHANGED) look();
        if (e.type == EVENT_KEY) press_key(e.key);
        if (e.type == PANEL_LEAVE) at = -1;
        if (e.type == EVENT_WHEEL && at == VOLUME) {
            set_volume(volume - 5 * e.wheel);
            save_volume();
        }
        if (e.type == EVENT_MOUSE) {
            bool down = e.buttons & MOUSE_LEFT, click = down && !(held & MOUSE_LEFT);
            int was = at;
            held = e.buttons;
            if (!sliding) at = thing_at(e.x, e.y);
            if (click && at == VOLUME) sliding = true;
            else if (click) press(at);
            if (sliding) set_volume((e.x - TRACK_X - 8) * 100 / (TRACK_W - 16));
            if (sliding && !down) {
                sliding = false;
                save_volume();
            } else if (!sliding && !click && at == was) {
                continue;                       /* nothing looks different */
            }
        }
        if (!usable(at)) at = -1;
        draw();
    }
}
