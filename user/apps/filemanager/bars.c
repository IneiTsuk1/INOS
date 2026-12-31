/* The parts of the window that Files draws itself: the tabs, the address as
   names to click on, and the titles over the columns: see filemanager.h. */
#include "filemanager.h"
#include "canvas.h"
#include "font.h"
#include "icon.h"
#include "theme.h"

const char *const sort_names[SORTS] = { "Name", "Date modified", "Type", "Size" };

static void draw_tabs(struct canvas *c, const struct ui_widget *w);
static void draw_crumbs(struct canvas *c, const struct ui_widget *w);
static void draw_heads(struct canvas *c, const struct ui_widget *w);

struct ui_widget tab_strip = UI_DRAWING_INIT(draw_tabs), crumbs = UI_DRAWING_INIT(draw_crumbs), heads = UI_DRAWING_INIT(draw_heads);

static void text_in(struct canvas *c, int x, int y, int width, int h, const char *s, uint32_t colour) {
    int size = theme()->text_size;
    if (width > 0) font_draw_in(c, x, y + (h - font_height(size)) / 2, width, s, colour, size);
}

static int width_of(const char *s) {
    return font_width(s, theme()->text_size);
}

void draw_line(struct canvas *c, const struct ui_widget *w) {
    canvas_fill(c, 0, 0, w->w, w->h, theme()->pressed);
}

/* ---- Tabs ------------------------------------------------------------------------------------- */

#define TAB_W     190
#define TAB_LEFT  6
#define CROSS_W   28                    /* its right end, */
#define PLUS_W    34                    /* and what is after them all */

static char tab_titles[TABS_MOST][64];
static int tab_count, tab_chosen;

void tabs_show(const char *const *titles, int count, int chosen) {
    for (int i = 0; i < count; i++) snprintf(tab_titles[i], sizeof(tab_titles[i]), "%s", titles[i]);
    tab_count = count;
    tab_chosen = chosen;
}

/* They get narrower together when they do not fit. */
static int tab_width(void) {
    int room = tab_strip.w - TAB_LEFT - PLUS_W - 4;
    return tab_count * TAB_W <= room || tab_count == 0 ? TAB_W : room / tab_count;
}

int tabs_at(int x, bool *close) {
    int wide = tab_width();
    *close = false;
    x -= TAB_LEFT;
    if (x < 0 || wide <= 0) return -1;
    if (x >= tab_count * wide) return x < tab_count * wide + PLUS_W ? tab_count : -1;
    *close = x % wide >= wide - CROSS_W && wide > 2 * CROSS_W;
    return x / wide;
}

int tabs_drop_at(int x) {
    int wide = tab_width(), i = wide > 0 ? (x - TAB_LEFT + wide / 2) / wide : 0;
    return i < 0 ? 0 : i > tab_count ? tab_count : i;
}

static void draw_tabs(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    int wide = tab_width(), high = w->h;
    canvas_fill(c, 0, 0, w->w, high, th->button);
    for (int i = 0; i < tab_count; i++) {
        int x = TAB_LEFT + i * wide;
        bool here = i == tab_chosen, cross = wide > 2 * CROSS_W;
        if (here) canvas_round(c, x, 5, wide - 2, high + 5, 8, th->face, 255);      /* it hangs over the lower edge */
        else if (i + 1 != tab_chosen) canvas_fill(c, x + wide - 2, 13, 1, high - 20, th->edge);
        icon_draw(c, x + 10, 12, 16, "folder");
        text_in(c, x + 33, 5, wide - 35 - (cross ? CROSS_W : 4), high - 6, tab_titles[i], here ? th->ink : th->dim);
        if (cross) icon_draw(c, x + wide - CROSS_W + 3, 12, 16, "do-close");
    }
    int x = TAB_LEFT + tab_count * wide + PLUS_W / 2, y = high / 2 + 2;
    canvas_fill(c, x - 5, y, 11, 1, th->ink);
    canvas_fill(c, x, y - 5, 1, 11, th->ink);
    if (w->drop_at) canvas_round(c, TAB_LEFT + tabs_drop_at(w->drop_at - 1) * wide - 3, 6, 4, high - 10, 2, th->accent, 255);
}

/* ---- The address ------------------------------------------------------------------------------ */

#define CRUMBS     40
#define CRUMB_LEFT 34                   /* after the icon */
#define CRUMB_GAP  20                   /* the arrow between two */

static struct crumb { char name[64]; size_t end; int x, w; } trail[CRUMBS];
static int crumb_count, crumb_first;    /* the first that there is room for */
static const char *crumb_icon = "folder";

void crumbs_show(const char *dir, size_t root, const char *label, const char *icon) {
    crumb_count = 1;
    crumb_icon = icon;
    trail[0].end = root;
    snprintf(trail[0].name, sizeof(trail[0].name), "%s", label);
    for (const char *p = dir + root; *p; ) {
        p += *p == '/';
        size_t n = strcspn(p, "/");
        if (n == 0) break;
        if (crumb_count == CRUMBS) {            /* the first after the root goes */
            memmove(&trail[1], &trail[2], sizeof(trail[0]) * (CRUMBS - 2));
            crumb_count--;
        }
        struct crumb *one = &trail[crumb_count++];
        snprintf(one->name, sizeof(one->name), "%.*s", (int)n, p);
        p += n;
        one->end = (size_t)(p - dir);
    }
}

/* Where they are: the last ones, if there is no room for all. */
static void lay_out(void) {
    int room = crumbs.w - CRUMB_LEFT - 30, all = 0;
    crumb_first = 0;
    for (int i = crumb_count - 1; i >= 0; i--) {
        trail[i].w = width_of(trail[i].name) + 8;
        all += trail[i].w + CRUMB_GAP;
        if (all > room && i < crumb_count - 1) {
            crumb_first = i + 1;
            break;
        }
    }
    int x = CRUMB_LEFT + CRUMB_GAP - 4;
    for (int i = crumb_first; i < crumb_count; i++) {
        if (trail[i].w > room) trail[i].w = room;
        trail[i].x = x;
        x += trail[i].w + CRUMB_GAP;
    }
}

size_t crumbs_at(int x) {
    lay_out();
    for (int i = crumb_first; i < crumb_count; i++) if (x >= trail[i].x - 4 && x < trail[i].x + trail[i].w + 4) return trail[i].end;
    return 0;
}

static void draw_crumbs(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    lay_out();
    canvas_round(c, 0, 0, w->w, w->h, 5, th->edge, 255);
    canvas_round(c, 1, 1, w->w - 2, w->h - 2, 4, th->field, 255);
    icon_draw(c, 11, (w->h - 16) / 2, 16, crumb_icon);
    for (int i = crumb_first; i < crumb_count; i++) {
        int x = trail[i].x - CRUMB_GAP / 2 - 1, y = w->h / 2;
        if (i == crumb_first && i > 0) {
            text_in(c, x - 5, 0, 16, w->h, "\u2026", th->dim);      /* there are more before it */
        } else {
            canvas_line(c, x - 2, y - 3, x + 1, y, th->dim);
            canvas_line(c, x + 1, y, x - 2, y + 3, th->dim);
        }
        text_in(c, trail[i].x + 4, 0, trail[i].w - 7, w->h, trail[i].name, th->ink);
    }
}

/* ---- The titles of the columns ------------------------------------------------------------------ */

static const struct ui_widget *over;
static const int *sorted_by, *shown_columns;
static const bool *downwards;

void heads_show(const struct ui_widget *list, const int *order, const bool *backwards, const int *columns) {
    over = list;
    sorted_by = order;
    downwards = backwards;
    shown_columns = columns;
}

int heads_at(int x) {
    int notes = ui_icons_notes_x(over) - heads.x;
    if (*shown_columns == 0 || x < notes) return SORT_NAME;
    int column = 1 + (x - notes) / NOTE_W;
    return column <= *shown_columns ? column : -1;
}

static void draw_heads(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    int notes = ui_icons_notes_x(over) - w->x;
    for (int i = 0; i <= *shown_columns; i++) {
        int x = i == 0 ? 12 : notes + (i - 1) * NOTE_W, wide = (i == 0 ? *shown_columns ? notes : w->w : NOTE_W) - 12;
        text_in(c, x, 4, wide, w->h - 6, sort_names[i], th->dim);
        if (i > 0) canvas_fill(c, x - 8, 7, 1, w->h - 14, th->pressed);
        if (i != *sorted_by) continue;
        int middle = x + width_of(sort_names[i]) / 2, tip = *downwards ? 5 : 2, ends = *downwards ? 2 : 5;
        canvas_line(c, middle - 3, ends, middle, tip, th->dim);
        canvas_line(c, middle, tip, middle + 3, ends, th->dim);
    }
    canvas_fill(c, 4, w->h - 1, w->w - 8, 1, th->button);
}
