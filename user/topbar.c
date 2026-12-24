/* topbar: the bar along the top of the desktop. At the left the button for
   the launcher and the title of the window with the keys, or what went wrong;
   in the middle the date and time; at the right the workspaces. The desktop
   starts it (user/desktop/shell.c), and puts glass under it. */
#include "libc.h"
#include "font.h"
#include "icon.h"
#include "panel.h"
#include "theme.h"

#define H           28              /* as TOP_BAR in user/desktop/desktop.h */
#define WORKSPACES  4
#define WORKSPACE_W 22
#define BUTTON_X    4
#define BUTTON_W    62
#define TITLE_X     80
#define RESTING     30              /* of 255: how bright a button is */

static int bar, width;
static struct canvas canvas;

/* What it shows. */
static char title[DISPLAY_ICON_AT], notice[DISPLAY_TEXT_MAX], when[32];
static bool used[WORKSPACES], launcher;
static int workspace;
static int under = -1;              /* the pointer is on: 0 the launcher's button, 1 to 4 a workspace */

static int button_x(int i) {
    return i == 0 ? BUTTON_X : width - 4 - (WORKSPACES + 1 - i) * WORKSPACE_W;
}

static int button_w(int i) {
    return i == 0 ? BUTTON_W : WORKSPACE_W - 3;
}

static int button_at(int x) {
    for (int i = 0; i <= WORKSPACES; i++) if (x >= button_x(i) && x < button_x(i) + button_w(i)) return i;
    return x < BUTTON_X ? 0 : -1;           /* the corner of the screen is easy to hit */
}

static void write_text(int x, int most, const char *s, uint32_t colour) {
    int size = theme()->text_size;
    font_draw_in(&canvas, x, (H - font_height(size)) / 2, most, s, colour, size);
}

static void draw(void) {
    const struct theme *th = theme();
    int middle = (width - font_width(when, th->text_size)) / 2;
    canvas_clear(&canvas, 0, 0, width, H);
    canvas_round(&canvas, BUTTON_X, 4, BUTTON_W, H - 8, 6, th->panel_edge, launcher ? 80 : under == 0 ? 60 : RESTING);
    if (launcher) canvas_round(&canvas, BUTTON_X + 8, H - 6, BUTTON_W - 16, 2, 1, th->accent, 255);
    icon_draw(&canvas, BUTTON_X + 5, (H - 16) / 2, 16, "inos");
    write_text(BUTTON_X + 25, BUTTON_W - 26, "INOS", th->panel_ink);
    write_text(TITLE_X, middle - TITLE_X - 20, notice[0] ? notice : title, notice[0] ? th->alert : th->panel_dim);
    write_text(middle, width, when, th->panel_ink);
    for (int i = 1; i <= WORKSPACES; i++) {     /* brighter if there are windows on it */
        char number[2] = { (char)('0' + i), '\0' };
        bool here = i - 1 == workspace;
        canvas_round(&canvas, button_x(i), 4, button_w(i), H - 8, 6, here ? th->accent : th->panel_edge,
                     here ? 255 : under == i ? 90 : used[i - 1] ? 60 : 16);
        write_text(button_x(i) + (button_w(i) - font_width(number, th->text_size)) / 2, WORKSPACE_W, number,
             here ? th->accent_ink : used[i - 1] ? th->panel_ink : th->panel_dim);
    }
    window_update(bar, 0, 0, width, H);
}

static void each_window(const struct display_message *m, void *context) {
    (void)context;
    if (m->type != DISPLAY_WINDOW) return;
    if (m->key >= 0 && m->key < WORKSPACES) used[m->key] = true;
    if (m->flags & DISPLAY_FOCUSED) snprintf(title, sizeof(title), "%s", m->text);
}

static void keep_notice(const struct display_message *m, void *context) {
    (void)context;
    if (m->type == DISPLAY_LINE) snprintf(notice, sizeof(notice), "%s", m->text);
}

static void look(void) {
    struct display_message m = { .type = DISPLAY_LIST };
    title[0] = notice[0] = '\0';
    memset(used, 0, sizeof(used));
    if (panel_ask(bar, &m, each_window, NULL) == 0) {
        workspace = m.key;
        launcher = m.flags & 1;
    }
    m = (struct display_message){ .type = DISPLAY_NOTICE };
    panel_ask(bar, &m, keep_notice, NULL);
}

static void click(int button) {
    struct display_message m = { .type = DISPLAY_LAUNCHER, .key = 2 };
    if (button > 0) m = (struct display_message){ .type = DISPLAY_WORKSPACE, .key = button - 1 };
    if (button >= 0) panel_ask(bar, &m, NULL, NULL);
}

int main(void) {
    int connection = channel_connect(DISPLAY_CHANNEL);
    struct display_message m = { .type = DISPLAY_SCREEN };
    if (connection < 0 || channel_send(connection, &m, sizeof(m), -1) < 0 ||
        channel_receive(connection, &m, sizeof(m), NULL) != sizeof(m) || m.error) {
        fprintf(stderr, "topbar: the desktop starts this\n");
        return 1;
    }
    close(connection);
    width = m.width;
    bar = panel_open(PANEL_BAR, width, H, 0);
    if (bar < 0) {
        fprintf(stderr, "topbar: cannot be the bar: %s\n", strerror(errno));
        return 1;
    }
    canvas = (struct canvas){ window_map(bar, width, H), width, H, width };
    canvas_keep_alpha();
    int held = 0;
    for (bool changed = true;;) {
        time_t now = time(NULL);
        struct tm t;
        char then[sizeof(when)];
        localtime_r(&now, &t);
        strftime(then, sizeof(then), "%a %d %b   %H:%M", &t);
        if (strcmp(then, when) != 0) {
            strcpy(when, then);
            changed = true;
        }
        if (changed) draw();
        changed = false;
        struct window_event e;
        int got = window_event(bar, &e, (uint64_t)(60 - t.tm_sec) * 1000);
        if (got < 0) return 1;
        if (got == 0) continue;
        if (e.type == EVENT_CLOSE) return 0;
        if (e.type == PANEL_CHANGED) {
            look();
            changed = true;
        }
        int at = e.type == EVENT_MOUSE ? button_at(e.x) : e.type == PANEL_LEAVE ? -1 : under;
        if (at != under) changed = true;
        under = at;
        if (e.type == EVENT_MOUSE) {
            if ((e.buttons & MOUSE_LEFT) && !(held & MOUSE_LEFT)) click(at);
            held = e.buttons;
        }
    }
}
