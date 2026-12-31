#include "desktop.h"

struct canvas screen;
struct rect outline;
static struct canvas background;    /* wallpaper and top bar, made once */
static struct layer background_picture;
static bool background_old;         /* the card has the one before */
static int display_fd;

#define MAX_DAMAGE 32
static struct rect damage[MAX_DAMAGE];
static int damage_count;

/* Counters, for "windows stats". */
struct counters { uint64_t frames, rects, pixels, us, max_us; };
static struct counters total, this_second, last_second;
static int64_t second_start;
static int drawn_rects;             /* in this frame */
static uint64_t drawn_pixels;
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
    damage_rect(with_shadow(frame_rect(w)));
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

/* ---- Drawing: wallpaper, icons, bar, then windows from the bottom up -------------------- */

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
    struct rect c = content_rect(w);
    fade_begin(on, w->shown);
    draw_frame(on, w, ox, oy);
    canvas_blit(on, c.x - ox, c.y - oy, &w->content);
    draw_over_content(on, w, ox, oy);
    fade_end(on, w->shown);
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

/* What was drawn in this frame, to show all of it at once: nobody sees half a frame. */
static struct display_rect drawn_parts[DISPLAY_SHOW_MAX];
static int part_count;

static void drawn(struct rect r) {
    if (part_count == DISPLAY_SHOW_MAX) {       /* so many: then one that has them all */
        struct rect all = r;
        for (int i = 0; i < part_count; i++) {
            const struct display_rect *p = &drawn_parts[i];
            all = rect_union(all, (struct rect){ p->x, p->y, p->width, p->height });
        }
        part_count = 0;
        r = all;
    }
    drawn_parts[part_count++] = (struct display_rect){ r.x, r.y, r.w, r.h };
}

static void compose_on_card(struct rect r, struct window *start);

/* Draw the rectangle r again. The wallpaper and the windows
   wholly below a drawing area that covers r are skipped: a program that
   redraws its own window costs one copy. */
static void compose(struct rect r) {
    drawn_rects++;
    drawn_pixels += (uint64_t)area(r);
    struct window *start = NULL;                /* the top window covering all of r */
    for (struct window *w = bottom; w; w = w->next) {
        if (!hidden(w) && w->shown == 255 && rect_contains(content_rect(w), r)) start = w;
    }
    if (card_draws()) {
        if (start) one_copy++;
        compose_on_card(r, start);
        drawn(r);
        return;
    }
    struct canvas view = canvas_part(&screen, r.x, r.y, r.w, r.h);
    struct window *next = start ? start : bottom;       /* the first to draw whole */
    if (start == NULL) {
        struct canvas wallpaper = canvas_part(&background, r.x, r.y, r.w, r.h);
        canvas_blit(&view, 0, 0, &wallpaper);
        draw_icons(&view, r.x, r.y, r);
        if (r.y < TOP_BAR) draw_bar(&view, r.x, r.y);
    } else {
        if (!over_content(start, r)) {
            struct rect c = content_rect(start);
            struct canvas part = canvas_part(&start->content, r.x - c.x, r.y - c.y, r.w, r.h);
            canvas_blit(&view, 0, 0, &part);
            next = start->next;
        }
        one_copy++;
    }
    for (struct window *w = next; w; w = w->next) {
        if (!hidden(w) && rect_overlaps(with_shadow(frame_rect(w)), r)) draw_window(&view, w, r.x, r.y);
    }
    const struct window *g;
    for (int i = 0; (g = ghost(i)); i++) {
        if (rect_overlaps(with_shadow(frame_rect(g)), r)) draw_window(&view, g, r.x, r.y);
    }
    if (outline.w > 0 && rect_overlaps(outline, r)) draw_outline(&view, r.x, r.y);
    draw_panels(&view, r.x, r.y, r);
    draw_switcher(&view, r.x, r.y, r);
    draw_drag(&view, r.x, r.y, r);
    drawn(r);
}

/* ---- The same by the graphics card ------------------------------------------------ */

static void paint_background(struct canvas *on, int x, int y, const void *what) {
    (void)what;
    paint_solid(on, -x, -y, &background);
}

/* A window with everything around it. */
static void paint_window(struct canvas *on, int x, int y, const void *what) {
    const struct window *w = what;
    struct rect all = with_shadow(frame_rect(w)), c = content_rect(w);
    int ox = all.x + x, oy = all.y + y;
    draw_frame(on, w, ox, oy);
    paint_solid(on, c.x - ox, c.y - oy, &w->content);
    draw_over_content(on, w, ox, oy);
}

/* Give the card what it does not have of the window yet. */
static void update_window(struct window *w) {
    struct rect all = with_shadow(frame_rect(w)), c = content_rect(w), old = w->content_old;
    int look = frame_look(w), left = c.x - all.x, top = c.y - all.y;
    if (picture_size(&w->picture, all.w, all.h)) {
        picture_paint(&w->picture, (struct rect){ 0, 0, all.w, all.h }, paint_window, w);
    } else {
        if (w->frame_old || w->look != look) {
            int low = top + c.h - GRIP;         /* here the frame reaches over the drawing area */
            picture_paint(&w->picture, (struct rect){ 0, 0, all.w, top }, paint_window, w);
            picture_paint(&w->picture, (struct rect){ 0, top, left, low - top }, paint_window, w);
            picture_paint(&w->picture, (struct rect){ left + c.w, top, all.w - left - c.w, low - top }, paint_window, w);
            picture_paint(&w->picture, (struct rect){ 0, low, all.w, all.h - low }, paint_window, w);
        }
        if (old.w) picture_paint(&w->picture, (struct rect){ left + old.x, top + old.y, old.w, old.h }, paint_window, w);
    }
    w->look = look;
    w->frame_old = false;
    w->content_old = (struct rect){ 0 };
}

static void card_window(struct window *w, struct rect r) {
    struct rect all = with_shadow(frame_rect(w));
    if (!rect_overlaps(all, r)) return;
    update_window(w);
    card_picture(&w->picture, all.x, all.y, r, w->shown);
}

static void card_outline(struct rect r) {
    for (int i = 0; i < 2 && outline.w > 0; i++) {
        uint32_t colour = i ? RGB(255, 255, 255) : RGB(0, 0, 0);
        int x = outline.x + i, y = outline.y + i, w = outline.w - 2 * i, h = outline.h - 2 * i;
        card_fill((struct rect){ x, y, w, 1 }, r, colour);
        card_fill((struct rect){ x, y + h - 1, w, 1 }, r, colour);
        card_fill((struct rect){ x, y, 1, h }, r, colour);
        card_fill((struct rect){ x + w - 1, y, 1, h }, r, colour);
    }
}

/* The rectangle r, from `start` up: see compose. */
static void compose_on_card(struct rect r, struct window *start) {
    if (start == NULL) {
        const struct rect all = { 0, 0, background.width, background.height };
        if (picture_size(&background_picture, all.w, all.h) || background_old) {
            picture_paint(&background_picture, all, paint_background, NULL);
        }
        background_old = false;
        card_picture(&background_picture, 0, 0, r, 255);
        card_icons(r);
        if (r.y < TOP_BAR) card_bar(r);
    }
    for (struct window *w = start ? start : bottom; w; w = w->next) if (!hidden(w)) card_window(w, r);
    struct window *g;
    for (int i = 0; (g = ghost(i)); i++) card_window(g, r);
    card_outline(r);
    card_panels(r);
    card_switcher(r);
    card_drag(r);
}

/* The glass that shows now, and which of it has to be drawn again. */
static struct rect glass[MAX_GLASS];
static bool glass_due[MAX_GLASS];
static int glass_count;

static void find_glass(void) {
    glass_count = panel_glass(glass);
    if (switcher_glass(&glass[glass_count])) glass_count++;
    for (int i = 0; i < glass_count; i++) if (!clip(&glass[i])) glass[i--] = glass[--glass_count];
    for (int i = 0; i < glass_count; i++) {     /* pieces that overlap are one */
        for (int j = i + 1; j < glass_count; j++) {
            if (!rect_overlaps(glass[i], glass[j])) continue;
            glass[i] = rect_union(glass[i], glass[j]);
            glass[j] = glass[--glass_count];
            i = -1;
            break;
        }
    }
    memset(glass_due, 0, sizeof(glass_due));
}

/* Draw r again, but not a part of a piece of glass: the blur needs everything
   under it. That piece is drawn whole, once, at the end, and r goes around it. */
static void compose_around(struct rect r) {
    if (r.w <= 0 || r.h <= 0) return;
    for (int i = 0; i < glass_count; i++) {
        struct rect g = glass[i];
        if (!rect_overlaps(r, g) || rect_contains(r, g)) continue;
        glass_due[i] = true;
        int top = r.y > g.y ? r.y : g.y, low = r.y + r.h < g.y + g.h ? r.y + r.h : g.y + g.h;
        compose_around((struct rect){ r.x, r.y, r.w, top - r.y });
        compose_around((struct rect){ r.x, low, r.w, r.y + r.h - low });
        compose_around((struct rect){ r.x, top, g.x - r.x, low - top });
        compose_around((struct rect){ g.x + g.w, top, r.x + r.w - g.x - g.w, low - top });
        return;
    }
    compose(r);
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

static void compose_damage(void) {
    find_glass();
    for (int i = 0; i < damage_count; i++) compose_around(damage[i]);
    for (int i = 0; i < glass_count; i++) if (glass_due[i]) compose(glass[i]);
}

int64_t compose_unseen(void) {
    int64_t start = now_us();
    compose_damage();
    if (card_draws()) card_finish();
    part_count = 0;
    damage_count = 0;
    return now_us() - start;
}

void compose_all(void) {
    int64_t start = now_us();
    next_second(start);
    drawn_rects = 0;
    drawn_pixels = 0;
    bool card = card_draws();
    compose_damage();
    if (card) {
        for (int i = 0; i < part_count; i++) card_show(&drawn_parts[i]);
        if (!card_finish()) {                   /* not any more: everything again, without it */
            part_count = 0;
            damage_count = 0;
            add_damage(0, 0, screen.width, screen.height);
            compose_damage();
            card = false;
        }
    }
    if (!card && part_count) display_show(display_fd, drawn_parts, part_count);
    part_count = 0;
    uint64_t took = (uint64_t)(now_us() - start);
    count(&total, drawn_rects, drawn_pixels, took);
    count(&this_second, drawn_rects, drawn_pixels, took);
    damage_count = 0;
}

/* ---- Starting ------------------------------------------------------------------------- */

/* The wallpaper, with the bar's glass on it: nothing under that moves. */
static void make_background(void) {
    wallpaper_draw(&background);
    if (login_screen) return;
    draw_glass(&background, (struct rect){ 0, 0, background.width, TOP_BAR }, 0, 0, 0, TINT);
    canvas_fill_alpha(&background, 0, TOP_BAR - 1, background.width, 1, theme()->panel_edge, 60);
}

void background_changed(void) {
    make_background();
    background_old = true;
    add_damage(0, 0, screen.width, screen.height);
}

void compose_restart(void) {
    card_start(display_fd);
    add_damage(0, 0, screen.width, screen.height);
}

bool compose_start(int display, const struct display_info *info) {
    display_fd = display;
    screen = (struct canvas){ display_map(display, info), (int)info->width, (int)info->height,
                              (int)(info->pitch / 4) };
    background = (struct canvas){ malloc((size_t)screen.width * (size_t)screen.height * 4),
                                  screen.width, screen.height, screen.width };
    if (screen.pixels == NULL || background.pixels == NULL) return false;
    second_start = now_us();
    card_start(display);
    background_changed();
    return true;
}
