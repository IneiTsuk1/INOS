/* dock: the floating bar at the bottom of the desktop. First the button for
   the launcher, then the programs in /etc/dock, then the other open windows
   of this workspace. A program that has windows here has a mark under it. A
   click starts it, or brings its window to the front, or minimises that; with
   several windows, each click shows the next. The desktop starts it
   (user/desktop/desktop/shell.c), and puts glass under it. */
#include "libc.h"
#include "apps.h"
#include "font.h"
#include "icon.h"
#include "panel.h"
#include "theme.h"

#define LIST_FILE   "/etc/dock"
#define LABEL_ROOM  34              /* above the glass, for the label of what is under the pointer */
#define H           52              /* of the glass */
#define CELL        46
#define PAD         6
#define LINE_ROOM   11              /* the line between the programs and the other windows */
#define ICON        32
#define MAX_APPS    12
#define MAX_WINDOWS 32
#define MAX_CELLS   (1 + MAX_APPS + MAX_WINDOWS)

struct open_window { int id; char title[DISPLAY_ICON_AT], icon[32]; bool minimised, focused; };

/* What a place in the dock stands for. */
struct cell {
    const struct app *app;          /* NULL: a window of a program that is not in the list */
    int window;                     /* in `windows`: the top one of its windows; -1: none */
    int next;                       /* the one below all its others */
    int count;
};

static struct app apps[MAX_APPS];
static int app_count;
static struct open_window windows[MAX_WINDOWS];     /* the bottom one first */
static int window_count, focused_id;
static struct cell cells[MAX_CELLS];                /* cells[0] is the launcher's */
static int cell_count;
static bool launcher;
static int dock, screen_width, under = -1;
static struct canvas canvas;

static void each_window(const struct display_message *m, void *context) {
    int here = *(int *)context;
    if (m->type != DISPLAY_WINDOW) return;
    if (m->flags & DISPLAY_FOCUSED) focused_id = m->kind ? m->kind : m->id;     /* a dialog stands for its window */
    if (m->kind || m->key != here || window_count == MAX_WINDOWS) return;
    struct open_window *w = &windows[window_count++];
    w->id = m->id;
    w->minimised = m->flags & DISPLAY_MINIMISED;
    snprintf(w->title, sizeof(w->title), "%s", m->text);
    snprintf(w->icon, sizeof(w->icon), "%s", m->text + DISPLAY_ICON_AT);
}

static void add_to(struct cell *c, int window) {
    if (c->count++ == 0) c->next = window;
    c->window = window;                         /* a later one is further up */
}

/* The cell for a program's windows: one for all with the same icon. Those
   without an icon of their own have nothing in common. */
static struct cell *cell_for(const struct open_window *w) {
    if (strcmp(w->icon, "program") == 0) return NULL;
    for (int i = 1; i < cell_count; i++) {
        const struct cell *c = &cells[i];
        const char *icon = c->app ? c->app->icon : windows[c->window].icon;
        if (strcmp(icon, w->icon) == 0) return &cells[i];
    }
    return NULL;
}

static int room_for(int count) {
    return 2 * PAD + count * CELL + (count > 1 + app_count ? LINE_ROOM : 0);
}

static void look(void) {
    struct display_message m = { .type = DISPLAY_LIST };
    int here = 0;
    if (panel_ask(dock, &m, NULL, NULL) == 0) here = m.key;     /* first: which workspace */
    m = (struct display_message){ .type = DISPLAY_LIST };
    window_count = focused_id = 0;
    if (panel_ask(dock, &m, each_window, &here) == 0) launcher = m.flags & LIST_LAUNCHER;
    cell_count = 0;
    cells[cell_count++] = (struct cell){ .window = -1 };
    for (int i = 0; i < app_count; i++) cells[cell_count++] = (struct cell){ .app = &apps[i], .window = -1 };
    /* In the order they opened, so that nothing moves when one is raised. */
    bool done[MAX_WINDOWS] = { false };
    for (int n = 0; n < window_count; n++) {
        int first = -1;
        for (int i = 0; i < window_count; i++) {
            if (!done[i] && (first < 0 || windows[i].id < windows[first].id)) first = i;
        }
        done[first] = true;
        if (cell_for(&windows[first]) || room_for(cell_count + 1) > screen_width) continue;
        cells[cell_count++] = (struct cell){ .window = first };     /* add_to counts it */
    }
    for (int i = 0; i < window_count; i++) {
        windows[i].focused = windows[i].id == focused_id;
        struct cell *c = cell_for(&windows[i]);
        for (int j = 1; c == NULL && j < cell_count; j++) if (!cells[j].app && cells[j].window == i) c = &cells[j];
        if (c) add_to(c, i);
    }
}

/* ---- Drawing -------------------------------------------------------------------------- */

static int cell_x(int i) {
    return PAD + i * CELL + (i > app_count ? LINE_ROOM : 0);
}

static const char *label_of(int i) {
    const struct cell *c = &cells[i];
    return i == 0 ? "All programs" : c->window >= 0 ? windows[c->window].title : c->app->label;
}

static void draw(void) {
    const struct theme *th = theme();
    int width = room_for(cell_count);
    if (width != canvas.width || canvas.pixels == NULL) {
        if (canvas.pixels) window_unmap(canvas.pixels, canvas.width, canvas.height);
        if (window_resize(dock, width, LABEL_ROOM + H) < 0) exit(1);
        canvas = (struct canvas){ window_map(dock, width, LABEL_ROOM + H), width, LABEL_ROOM + H, width };
        if (canvas.pixels == NULL) exit(1);
    }
    canvas_clear(&canvas, 0, 0, canvas.width, canvas.height);
    for (int i = 0; i < cell_count; i++) {
        const struct cell *c = &cells[i];
        int x = cell_x(i), y = LABEL_ROOM + (H - CELL) / 2;
        bool active = i == 0 ? launcher : c->window >= 0 && windows[c->window].focused;
        if (i == under || active) canvas_round(&canvas, x + 1, y + 1, CELL - 2, CELL - 2, 10, th->panel_edge, i == under ? 70 : 40);
        icon_draw(&canvas, x + (CELL - ICON) / 2, y + (CELL - ICON) / 2 - 2, ICON,
                  i == 0 ? "apps" : c->app ? c->app->icon : windows[c->window].icon);
        if (active || c->count > 0) {           /* longer under the one with the keys */
            int w = active ? 16 : 5;
            canvas_round(&canvas, x + (CELL - w) / 2, y + CELL - 6, w, 3, 2, active ? th->accent : th->panel_dim, 255);
        }
    }
    if (cell_count > 1 + app_count) {
        canvas_fill_alpha(&canvas, cell_x(app_count) + CELL + LINE_ROOM / 2, LABEL_ROOM + 12, 1, H - 24, th->panel_edge, 90);
    }
    if (under >= 0 && under < cell_count) {
        const char *label = label_of(under);
        int size = th->text_size, w = font_width(label, size) + 20, x = cell_x(under) + (CELL - w) / 2;
        if (w > canvas.width) w = canvas.width;
        if (x > canvas.width - w) x = canvas.width - w;
        if (x < 0) x = 0;
        canvas_round(&canvas, x, 2, w, 24, 8, th->panel_dim, 110);
        canvas_round(&canvas, x + 1, 3, w - 2, 22, 7, th->panel, 240);
        font_draw_in(&canvas, x + 10, 2 + (24 - font_height(size)) / 2, w - 18, label, th->panel_ink, size);
    }
    window_update(dock, 0, 0, canvas.width, canvas.height);
}

/* ---- The mouse -------------------------------------------------------------------------- */

static int cell_at(int x) {
    for (int i = 0; i < cell_count; i++) if (x >= cell_x(i) && x < cell_x(i) + CELL) return i;
    return -1;
}

static void click(int i) {
    struct display_message m = { .type = DISPLAY_SHOW, .id = PANEL_LAUNCHER, .key = 2 };
    if (i < 0) return;
    if (i > 0) {
        const struct cell *c = &cells[i];
        if (c->window < 0) {
            m = (struct display_message){ .type = DISPLAY_START };
            snprintf(m.text, sizeof(m.text), "%s", c->app->command);
        } else {
            const struct open_window *w = &windows[c->window];
            m = (struct display_message){ .type = DISPLAY_RAISE, .id = w->id };
            if (w->focused && c->count == 1) m.type = DISPLAY_MINIMISE;
            else if (w->focused) m.id = windows[c->next].id;
        }
    }
    panel_ask(dock, &m, NULL, NULL);
}

int main(void) {
    app_count = apps_load(LIST_FILE, apps, MAX_APPS);
    dock = panel_open(PANEL_DOCK, room_for(1), LABEL_ROOM + H, LABEL_ROOM);
    struct display_message m = { .type = DISPLAY_SCREEN };
    if (dock < 0 || panel_ask(dock, &m, NULL, NULL) < 0) {
        fprintf(stderr, "dock: the desktop starts this (%s)\n", strerror(errno));
        return 1;
    }
    screen_width = m.width;
    canvas_keep_alpha();
    look();
    draw();
    for (int held = 0;;) {
        struct window_event e;
        int got = window_event(dock, &e, 60000);
        if (got < 0) return 1;
        if (got == 0) continue;
        if (e.type == EVENT_CLOSE) return 0;
        int was = under;
        if (e.type == PANEL_CHANGED) look();
        if (e.type == EVENT_MOUSE) under = cell_at(e.x);
        if (e.type == PANEL_LEAVE) under = -1;
        if (under != was || e.type == PANEL_CHANGED || e.type == EVENT_THEME) draw();
        if (e.type == EVENT_MOUSE) {
            if ((e.buttons & MOUSE_LEFT) && !(held & MOUSE_LEFT)) click(under);
            held = e.buttons;
        }
    }
}
