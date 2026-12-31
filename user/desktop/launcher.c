/* launcher: every program, with a search. At the left who is logged in, and
   how to end; at the right the search and the programs that match it. Type to
   search, the arrows choose, Enter starts, Esc closes. It has the installed apps
   (docs/apps.md) and the programs in /etc/desktop.menu; the terminal and the
   clock are always there.

   The desktop starts it (user/desktop/desktop/shell.c), puts glass under it, and
   shows it when it is asked for; until then it waits, drawn already. */
#include "libc.h"
#include "apps.h"
#include "font.h"
#include "icon.h"
#include "panel.h"
#include "session.h"
#include "theme.h"
#include "utf8.h"

#define LIST_FILE "/etc/desktop.menu"
#define W        680
#define H        440
#define SIDE_W   176                /* the part at the left */
#define PAD      16
#define SEARCH_X (SIDE_W + PAD)
#define SEARCH_W (W - SEARCH_X - PAD)
#define SEARCH_H 34
#define GRID_Y   (PAD + SEARCH_H + 14)
#define COLUMNS  4
#define CELL_W   (SEARCH_W / COLUMNS)
#define CELL_H   104
#define ROWS     3
#define ICON     48
#define ROW_H    34                 /* at the left */
#define MAX_APPS 60

/* The ways to end are found by the search too. */
static const struct ending { const char *label, *icon; int code; } endings[] = {
    { "Log out", "logout", SESSION_DONE },
    { "Sleep", "sleep", SESSION_SLEEP },
    { "Restart", "restart", SESSION_RESTART },
    { "Shut down", "power", SESSION_SHUT_DOWN },
    { "Text console", "terminal", SESSION_TEXT_CONSOLE },       /* root only, in recovery mode: it is a root shell */
};
#define ENDINGS ((int)(sizeof(endings) / sizeof(endings[0])))
static int ending_count = ENDINGS;

static struct app apps[MAX_APPS];
static int app_count;
static int found[MAX_APPS + ENDINGS], found_count;        /* what matches: an app, or app_count + an ending */
static int chosen = -1, top_row;                    /* in `found`; the first row that shows */
static int side = -1;                               /* the ending under the pointer */
static char search[64];
static int panel;
static struct canvas canvas;
static char user[32];

static const char *label_of(int i) {
    return i < app_count ? apps[i].label : endings[i - app_count].label;
}

/* Is `part` in `text`, in small letters or capitals? */
static bool has(const char *text, const char *part) {
    size_t n = strlen(part);
    for (; strlen(text) >= n; text++) if (strncasecmp(text, part, n) == 0) return true;
    return false;
}

static void find(void) {
    found_count = 0;
    for (int i = 0; i < app_count + (search[0] ? ending_count : 0); i++) {
        if (has(label_of(i), search)) found[found_count++] = i;
    }
    chosen = search[0] && found_count > 0 ? 0 : -1;     /* nothing typed: nothing chosen yet */
    top_row = 0;
}

/* ---- Drawing -------------------------------------------------------------------------------- */

static void write_text(int x, int y, int h, int most, const char *s, uint32_t colour) {
    int size = theme()->text_size;
    font_draw_in(&canvas, x, y + (h - font_height(size)) / 2, most, s, colour, size);
}

static int ending_y(int i) {
    return H - PAD - 24 - (ending_count - i) * ROW_H;
}

static void draw_side(void) {
    const struct theme *th = theme();
    char initial[5] = { 0 };
    const char *name = user;
    utf8_put(initial, toupper(utf8_next(&name)));
    canvas_fill_alpha(&canvas, SIDE_W, PAD, 1, H - 2 * PAD, th->panel_edge, 50);
    canvas_round(&canvas, PAD, PAD, 34, 34, 17, th->accent, 255);
    font_draw(&canvas, PAD + (34 - font_width(initial, 18)) / 2, PAD + (34 - font_height(18)) / 2, initial, th->accent_ink, 18);
    write_text(PAD + 44, PAD, 34, SIDE_W - PAD - 52, user, th->panel_ink);
    for (int i = 0; i < ending_count; i++) {
        int y = ending_y(i);
        if (i == side) canvas_round(&canvas, 8, y, SIDE_W - 16, ROW_H - 2, 8, th->panel_edge, 60);
        icon_draw(&canvas, PAD, y + (ROW_H - 2 - 16) / 2, 16, endings[i].icon);
        write_text(PAD + 26, y, ROW_H - 2, SIDE_W - PAD - 34, endings[i].label, th->panel_ink);
    }
    write_text(PAD, H - PAD - 14, 20, SIDE_W - PAD - 6, "Alt+Tab: next window", th->panel_dim);
}

static void draw(void) {
    const struct theme *th = theme();
    canvas_clear(&canvas, 0, 0, W, H);
    draw_side();
    canvas_round(&canvas, SEARCH_X, PAD, SEARCH_W, SEARCH_H, 10, th->panel_edge, 40);
    icon_draw(&canvas, SEARCH_X + 10, PAD + (SEARCH_H - 16) / 2, 16, "search");
    write_text(SEARCH_X + 36, PAD, SEARCH_H, SEARCH_W - 48, search[0] ? search : "Search programs", search[0] ? th->panel_ink : th->panel_dim);
    int cursor = SEARCH_X + 36 + (search[0] ? font_width(search, th->text_size) : -3);
    if (cursor < W - PAD - 8) canvas_fill(&canvas, cursor + 1, PAD + 9, 1, SEARCH_H - 18, th->panel_ink);
    if (found_count == 0) write_text(SEARCH_X + 4, GRID_Y, 30, SEARCH_W, "Nothing has that name.", th->panel_dim);
    for (int i = top_row * COLUMNS; i < found_count && i < (top_row + ROWS) * COLUMNS; i++) {
        int n = found[i], x = SEARCH_X + i % COLUMNS * CELL_W, y = GRID_Y + (i / COLUMNS - top_row) * CELL_H;
        const char *label = label_of(n);
        int wide = font_width(label, th->text_size);
        if (wide > CELL_W - 12) wide = CELL_W - 12;
        if (i == chosen) canvas_round(&canvas, x + 2, y, CELL_W - 4, CELL_H - 4, 12, th->accent, 255);
        icon_draw(&canvas, x + (CELL_W - ICON) / 2, y + 12, ICON, n < app_count ? apps[n].icon : endings[n - app_count].icon);
        write_text(x + (CELL_W - wide) / 2, y + 12 + ICON + 6, 24, wide, label, i == chosen ? th->accent_ink : th->panel_ink);
    }
    window_update(panel, 0, 0, W, H);
}

/* ---- Doing something ---------------------------------------------------------------------------- */

static void hide(void) {
    struct display_message m = { .type = DISPLAY_SHOW, .id = PANEL_LAUNCHER, .key = 0 };
    panel_ask(panel, &m, NULL, NULL);
}

static void end(int code) {
    struct display_message m = { .type = DISPLAY_SESSION, .key = code };
    hide();                                     /* first: after a sleep it must not be there */
    panel_ask(panel, &m, NULL, NULL);
}

static void find_clock(const struct display_message *m, void *context) {
    if (m->type == DISPLAY_WINDOW && strcmp(m->text, "Clock") == 0) *(int *)context = m->id;
}

static void choose(int i) {
    if (i < 0 || i >= found_count) return;
    if (found[i] >= app_count) {
        end(endings[found[i] - app_count].code);
        return;
    }
    const struct app *app = &apps[found[i]];
    struct display_message m = { .type = DISPLAY_LIST };
    int clock = 0;
    if (strcmp(app->icon, "clock") == 0) panel_ask(panel, &m, find_clock, &clock);     /* one is enough */
    if (clock) {
        m = (struct display_message){ .type = DISPLAY_RAISE, .id = clock };
        panel_ask(panel, &m, NULL, NULL);
        hide();
    } else {
        m = (struct display_message){ .type = DISPLAY_START };
        snprintf(m.text, sizeof(m.text), "%s", app->command);
        panel_ask(panel, &m, NULL, NULL);
    }
}

static void select_cell(int i) {
    if (i < 0) i = 0;
    if (i >= found_count) i = found_count - 1;
    chosen = i;
    if (i < 0) return;
    if (i / COLUMNS < top_row) top_row = i / COLUMNS;
    if (i / COLUMNS >= top_row + ROWS) top_row = i / COLUMNS - ROWS + 1;
}

static void press_key(int key) {
    size_t length = strlen(search);
    if (key == 27 && length == 0) {
        hide();
    } else if (key == 27) {
        search[0] = '\0';
        find();
    } else if (key == '\n') {
        choose(chosen);
    } else if (key == KEY_LEFT || key == KEY_RIGHT || key == KEY_UP || key == KEY_DOWN) {
        int step = key == KEY_LEFT ? -1 : key == KEY_RIGHT ? 1 : key == KEY_UP ? -COLUMNS : COLUMNS;
        /* Up from the first row and down from the last stay where they are. */
        if (chosen < 0) select_cell(0);
        else if (chosen + step >= 0 && chosen + step < found_count) select_cell(chosen + step);
    } else if (key == '\b' || key == 127) {
        search[utf8_before(search, length)] = '\0';
        find();
    } else if (key >= ' ' && key < 127 && length + 1 < sizeof(search)) {
        search[length] = (char)key;
        search[length + 1] = '\0';
        find();
    }
}

static int cell_at(int x, int y) {
    if (x < SEARCH_X || x >= SEARCH_X + COLUMNS * CELL_W || y < GRID_Y || y >= GRID_Y + ROWS * CELL_H) return -1;
    int i = (top_row + (y - GRID_Y) / CELL_H) * COLUMNS + (x - SEARCH_X) / CELL_W;
    return i < found_count ? i : -1;
}

static int ending_at(int x, int y) {
    for (int i = 0; i < ending_count; i++) {
        if (x >= 8 && x < SIDE_W - 8 && y >= ending_y(i) && y < ending_y(i) + ROW_H - 2) return i;
    }
    return -1;
}

static void add_app(const char *label, const char *name) {
    struct app *a = &apps[app_count++];
    for (int i = 0; i < app_count - 1; i++) {
        if (strcmp(apps[i].icon, name) == 0) {  /* the list has it already */
            app_count--;
            return;
        }
    }
    snprintf(a->label, sizeof(a->label), "%s", label);
    snprintf(a->command, sizeof(a->command), "/bin/%s", name);
    snprintf(a->icon, sizeof(a->icon), "%s", name);
}

/* The installed apps first, then the other programs. */
static void load_apps(void) {
    app_count = apps_add_installed(apps, 0, MAX_APPS / 2);
    app_count += apps_load(LIST_FILE, apps + app_count, MAX_APPS - 2 - app_count);
    add_app("Terminal", "terminal");
    add_app("Clock", "clock");
}

/* Was the machine booted to the text console (recovery mode)? */
static bool in_recovery(void) {
    char line[256] = "", *next;
    FILE *f = fopen("/proc/cmdline", "re");
    if (f == NULL) return false;
    fgets(line, sizeof(line), f);
    fclose(f);
    for (char *word = strtok_r(line, " \n", &next); word; word = strtok_r(NULL, " \n", &next)) {
        if (strcmp(word, "recovery") == 0 || strcmp(word, "text") == 0) return true;
    }
    return false;
}

int main(void) {
    load_apps();
    if (geteuid() != 0 || !in_recovery()) ending_count--;
    const struct passwd *who = getpwuid(geteuid());
    snprintf(user, sizeof(user), "%s", who ? who->pw_name : "?");
    panel = panel_open(PANEL_LAUNCHER, W, H, 0);
    if (panel < 0) {
        fprintf(stderr, "launcher: the desktop starts this (%s)\n", strerror(errno));
        return 1;
    }
    canvas = (struct canvas){ window_map(panel, W, H), W, H, W };
    canvas_keep_alpha();
    find();
    draw();
    for (int held = 0;;) {
        struct window_event e;
        int got = window_event(panel, &e, 60000);
        if (got < 0) return 1;
        if (got == 0 || e.type == PANEL_CHANGED) continue;
        if (e.type == EVENT_CLOSE) return 0;
        if (e.type == EVENT_FOCUS && e.key == 0) {      /* hidden: ready for the next time */
            search[0] = '\0';
            side = -1;
            held = 0;                           /* nobody tells us when that button is let go */
            find();
        }
        if (e.type == EVENT_FOCUS && e.key != 0) {      /* shown: an app may have come or gone */
            load_apps();
            find();
        }
        if (e.type == EVENT_KEY) press_key(e.key);
        if (e.type == PANEL_LEAVE) side = -1;
        if (e.type == EVENT_WHEEL) {
            int last = (found_count + COLUMNS - 1) / COLUMNS - ROWS;
            top_row += e.wheel;
            if (top_row > last) top_row = last;
            if (top_row < 0) top_row = 0;
        }
        if (e.type == EVENT_MOUSE) {
            int cell = cell_at(e.x, e.y), was_side = side, was = chosen;
            bool click = (e.buttons & MOUSE_LEFT) && !(held & MOUSE_LEFT);
            held = e.buttons;
            side = ending_at(e.x, e.y);
            if (cell >= 0) chosen = cell;
            if (click && side >= 0) end(endings[side].code);
            else if (click) choose(cell);
            else if (side == was_side && chosen == was) continue;       /* nothing looks different */
        }
        draw();
    }
}
