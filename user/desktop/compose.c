#include "desktop.h"

struct canvas screen;
struct rect outline;
static struct canvas background;    /* wallpaper and top bar, made once */
static int display_fd;

#define MAX_DAMAGE 32
static struct rect damage[MAX_DAMAGE];
static int damage_count;

/* Counters, for "windows stats". */
struct counters { uint64_t frames, rects, pixels, us, max_us; };
static struct counters total, this_second, last_second;
static int64_t second_start;
static uint64_t one_copy;           /* rectangles inside one window's drawing area */

/* ---- What changed ------------------------------------------------------------------ */

static int64_t area(struct rect r) { return (int64_t)r.w * r.h; }

/* Cut a rectangle to the screen. False if nothing is left. */
static bool clip(struct rect *r) {
    if (r->x < 0) { r->w += r->x; r->x = 0; }
    if (r->y < 0) { r->h += r->y; r->y = 0; }
    if (r->x + r->w > screen.width)  r->w = screen.width - r->x;
    if (r->y + r->h > screen.height) r->h = screen.height - r->y;
    return r->w > 0 && r->h > 0;
}

/* Add a rectangle to draw again. Rectangles that overlap are joined when
   their union costs little more than the two (so a window moving a few
   pixels is one rectangle, but two far corners stay two); when the list is
   full, the two whose union adds least are joined. */
void damage_rect(struct rect r) {
    if (!clip(&r)) return;
    for (int i = 0; i < damage_count; i++) {
        if (rect_contains(damage[i], r)) return;
        struct rect u = rect_union(damage[i], r);
        if (rect_contains(r, damage[i]) ||
            (rect_overlaps(damage[i], r) && area(u) <= area(damage[i]) + area(r))) {
            r = u;                              /* take it out, and add the union */
            damage[i] = damage[--damage_count];
            i = -1;                             /* the union may now meet others */
        }
    }
    if (damage_count == MAX_DAMAGE) {
        int best_i = 0, best_j = 1;
        int64_t best = INT64_MAX;
        for (int i = 0; i < damage_count; i++) {
            for (int j = i + 1; j < damage_count; j++) {
                int64_t extra = area(rect_union(damage[i], damage[j])) - area(damage[i]) - area(damage[j]);
                if (extra < best) { best = extra; best_i = i; best_j = j; }
            }
        }
        damage[best_i] = rect_union(damage[best_i], damage[best_j]);
        damage[best_j] = damage[--damage_count];
    }
    damage[damage_count++] = r;
}

void add_damage(int x, int y, int w, int h) {
    damage_rect((struct rect){ x, y, w, h });
}

void damage_window(const struct window *w) {
    struct rect f = frame_rect(w);
    add_damage(f.x, f.y, f.w + SHADOW, f.h + SHADOW);
}

void damage_frame(const struct window *w) {
    struct rect f = frame_rect(w);
    if (w->minimised) return;
    add_damage(f.x, f.y, f.w, TITLE_H);
    add_damage(f.x, f.y + TITLE_H, BORDER, f.h - TITLE_H);
    add_damage(f.x + f.w - BORDER, f.y + TITLE_H, BORDER, f.h - TITLE_H);
    add_damage(f.x, f.y + f.h - BORDER, f.w, BORDER);
}

void damage_outline(void) {
    struct rect o = outline;
    if (o.w == 0) return;
    add_damage(o.x, o.y, o.w, 2);               /* only its four edges */
    add_damage(o.x, o.y + o.h - 2, o.w, 2);
    add_damage(o.x, o.y, 2, o.h);
    add_damage(o.x + o.w - 2, o.y, 2, o.h);
}

bool have_damage(void) {
    return damage_count > 0;
}

/* ---- Drawing: wallpaper, taskbar, then windows from the bottom up -------------------- */

void draw_text(struct canvas *on, int x, int y, int width, int h, const char *text, uint32_t colour) {
    int size = theme()->text_size;
    font_draw_in(on, x, y + (h - font_height(size)) / 2, width, text, colour, size);
}

int text_width(const char *text) {
    return font_width(text, theme()->text_size);
}

/* Everything is drawn on a canvas that is a part of the screen, whose top
   left corner is at (ox, oy). */
static void draw_window(struct canvas *on, const struct window *w, int ox, int oy) {
    struct rect f = frame_rect(w), c = close_box(w), m = minimise_box(w);
    const struct theme *th = theme();
    const uint32_t white = th->frame_ink;
    int x = f.x - ox, y = f.y - oy;
    canvas_fill_alpha(on, x + SHADOW, y + f.h, f.w, SHADOW, RGB(0, 0, 0), 90);
    canvas_fill_alpha(on, x + f.w, y + SHADOW, SHADOW, f.h - SHADOW, RGB(0, 0, 0), 90);
    uint32_t frame = w == focus ? th->accent : th->frame;
    canvas_fill(on, x, y, f.w, TITLE_H, frame);
    canvas_fill(on, x, y + TITLE_H, BORDER, f.h - TITLE_H, frame);
    canvas_fill(on, x + f.w - BORDER, y + TITLE_H, BORDER, f.h - TITLE_H, frame);
    canvas_fill(on, x, y + f.h - BORDER, f.w, BORDER, frame);
    draw_text(on, x + 10, y, (login_screen ? f.w : m.x - f.x) - BOX_GAP - 10, TITLE_H, w->title,
              w == focus ? th->accent_ink : white);
    if (!login_screen) {
        int bx = c.x - ox, by = c.y - oy;
        canvas_fill(on, bx, by, BOX_SIZE, BOX_SIZE, th->close);
        canvas_line(on, bx + 4, by + 4, bx + 11, by + 11, white);
        canvas_line(on, bx + 11, by + 4, bx + 4, by + 11, white);
        canvas_fill(on, m.x - ox, m.y - oy, BOX_SIZE, BOX_SIZE, th->box);
        canvas_fill(on, m.x - ox + 4, m.y - oy + 11, 8, 2, white);
    }
    canvas_blit(on, x + BORDER, y + TITLE_H, &w->content);
    if (w->resizable) {                         /* the corner: three short diagonal lines */
        struct rect g = grip_rect(w);
        int x1 = g.x + GRIP - 2 - ox, y1 = g.y + GRIP - 2 - oy;
        for (int i = 3; i <= 11; i += 4) {
            canvas_line(on, x1 - i, y1, x1, y1 - i, RGB(30, 41, 59));
            canvas_line(on, x1 - i + 1, y1, x1, y1 - i + 1, RGB(203, 213, 225));
        }
    }
}

static void draw_outline(struct canvas *on, int ox, int oy) {
    for (int i = 0; i < 2; i++) {               /* two pixels wide: white inside black */
        uint32_t colour = i ? RGB(255, 255, 255) : RGB(0, 0, 0);
        int x = outline.x + i - ox, y = outline.y + i - oy, w = outline.w - 2 * i, h = outline.h - 2 * i;
        canvas_fill(on, x, y, w, 1, colour);
        canvas_fill(on, x, y + h - 1, w, 1, colour);
        canvas_fill(on, x, y, 1, h, colour);
        canvas_fill(on, x + w - 1, y, 1, h, colour);
    }
}

/* Draw the rectangle r again, and show it. The wallpaper and the windows
   wholly below a drawing area that covers r are skipped: a program that
   redraws its own window costs one copy. */
static void compose(struct rect r) {
    struct canvas view = canvas_part(&screen, r.x, r.y, r.w, r.h);
    struct window *start = NULL;                /* the top window covering all of r */
    for (struct window *w = bottom; w; w = w->next) {
        /* Not its corner: the resize grip is drawn over the pixels. */
        if (!w->minimised && rect_contains(content_rect(w), r)) start = w;
    }
    struct window *next = start ? start : bottom;       /* the first to draw whole */
    if (start == NULL) {
        struct canvas wallpaper = canvas_part(&background, r.x, r.y, r.w, r.h);
        canvas_blit(&view, 0, 0, &wallpaper);
        draw_shell(&view, r.x, r.y, r.y < TOP_BAR);
    } else {
        if (!(start->resizable && rect_overlaps(grip_rect(start), r))) {
            struct rect c = content_rect(start);
            struct canvas part = canvas_part(&start->content, r.x - c.x, r.y - c.y, r.w, r.h);
            canvas_blit(&view, 0, 0, &part);
            next = start->next;
        }
        one_copy++;
    }
    for (struct window *w = next; w; w = w->next) {
        struct rect f = frame_rect(w);
        f.w += SHADOW;
        f.h += SHADOW;
        if (!w->minimised && rect_overlaps(f, r)) draw_window(&view, w, r.x, r.y);
    }
    if (outline.w > 0 && rect_overlaps(outline, r)) draw_outline(&view, r.x, r.y);
    draw_menu(&view, r.x, r.y, r);
    display_present(display_fd, r.x, r.y, r.w, r.h);
}

/* ---- Counting ------------------------------------------------------------------------ */

static void count(struct counters *c, int rects, uint64_t pixels, uint64_t us) {
    c->frames++;
    c->rects += (uint64_t)rects;
    c->pixels += pixels;
    c->us += us;
    if (us > c->max_us) c->max_us = us;
}

static void next_second(int64_t now) {
    if (now - second_start < 1000000) return;
    /* Nothing was drawn in the last whole second if this one began long ago. */
    last_second = now - second_start < 2000000 ? this_second : (struct counters){ 0 };
    this_second = (struct counters){ 0 };
    second_start = now;
}

int stats_line(int line, char *out, size_t size) {
    const struct counters *l = &last_second, *t = &total;
    next_second(now_us());
    switch (line) {
    case 0:
        return snprintf(out, size, "Desktop: %lu frames in the last second (it draws only when something changes)",
                        l->frames);
    case 1:
        return snprintf(out, size, "  last second: %lu rectangles, %lu pixels, %lu us a frame, at most %lu us",
                        l->rects, l->pixels, l->frames ? l->us / l->frames : 0, l->max_us);
    case 2:
        return snprintf(out, size, "  in all: %lu frames, %lu rectangles, %lu pixels, %lu us a frame, at most %lu us",
                        t->frames, t->rects, t->pixels, t->frames ? t->us / t->frames : 0, t->max_us);
    case 3:
        return snprintf(out, size, "  %lu rectangles were inside one window: drawn without what is below", one_copy);
    }
    return 0;
}

void compose_all(void) {
    int64_t start = now_us();
    uint64_t pixels = 0;
    next_second(start);
    for (int i = 0; i < damage_count; i++) {
        compose(damage[i]);
        pixels += (uint64_t)area(damage[i]);
    }
    uint64_t took = (uint64_t)(now_us() - start);
    count(&total, damage_count, pixels, took);
    count(&this_second, damage_count, pixels, took);
    damage_count = 0;
}

/* ---- Starting ------------------------------------------------------------------------- */

#define WALLPAPER "/pictures/wallpaper.bmp"

bool compose_start(int display, const struct display_info *info) {
    display_fd = display;
    screen = (struct canvas){ display_map(display, info), (int)info->width, (int)info->height,
                              (int)(info->pitch / 4) };
    background = (struct canvas){ malloc((size_t)screen.width * (size_t)screen.height * 4),
                                  screen.width, screen.height, screen.width };
    if (screen.pixels == NULL || background.pixels == NULL) return false;
    for (int y = 0; y < background.height; y++) {   /* behind, or instead of, the wallpaper */
        int t = y * 255 / background.height;
        canvas_fill(&background, 0, y, background.width, 1, RGB(20 + t / 4, 30 + t / 5, 70 + t / 3));
    }
    struct canvas picture;
    const char *problem = bmp_load(WALLPAPER, &picture);
    if (problem) {
        fprintf(stderr, "desktop: %s: %s\n", WALLPAPER, problem);
    } else {
        canvas_image(&background, 0, 0, background.width, background.height, &picture);
        free(picture.pixels);
    }
    if (!login_screen) canvas_fill_alpha(&background, 0, 0, background.width, TOP_BAR, RGB(0, 0, 0), 150);
    second_start = now_us();
    add_damage(0, 0, screen.width, screen.height);
    return true;
}
