/* The desktop drawn by the graphics card (display_draw, docs/graphics.md).

   Everything on the screen is a picture that the card keeps: the wallpaper, each window
   with its shadow and its frame, each panel, and so on. We draw those, with alpha, with the same
   functions as without a card, and only when they change. What the card does is
   put them together, for each part of the screen that changed: compose.c says in which order.

   The commands collect in a list. New pixels go to the card by way of the display's
   memory, which is no picture meanwhile. If the card cannot do it, or stops doing it,
   compose.c draws in that memory instead. */
#include "desktop.h"

static int display_fd;
static bool draws;
static unsigned start;              /* counts card_start: pictures from before it are gone */
static struct display_draw list[DISPLAY_DRAW_MAX];
static int count;
static size_t used;                 /* pixels of the display's memory that commands in the list need */
static bool taken[DRAW_PICTURES + 1];
static bool painting;

bool card_start(int display) {
    const struct display_draw forget = { .what = DRAW_FORGET };
    display_fd = display;
    start++;
    count = 0;
    used = 0;
    memset(taken, 0, sizeof(taken));
    draws = display_draw(display, &forget, 1) == 0;
    return draws;
}

void card_stop(void) {
    draws = false;
    start++;
    count = 0;
    used = 0;
}

bool card_draws(void) {
    return draws;
}

bool card_painting(void) {
    return painting;
}

static void send(void) {
    if (count > 0 && draws && display_draw(display_fd, list, count) < 0) draws = false;
    count = 0;
    used = 0;
}

bool card_finish(void) {
    send();
    return draws;
}

static struct display_draw *add(uint32_t what, struct rect at) {
    if (count == DISPLAY_DRAW_MAX) send();
    list[count] = (struct display_draw){ .what = what, .x = at.x, .y = at.y, .width = at.w, .height = at.h };
    return &list[count++];
}

/* ---- Pictures ------------------------------------------------------------------------ */

static bool is_there(const struct layer *p) {
    return p->number != 0 && p->start == start;
}

void picture_free(struct layer *p) {
    if (is_there(p)) {
        add(DRAW_FREE, (struct rect){ 0 })->picture = p->number;
        taken[p->number] = false;
    }
    *p = (struct layer){ 0 };
}

bool picture_size(struct layer *p, int w, int h) {
    if (is_there(p) && p->w == w && p->h == h) return false;
    picture_free(p);
    uint32_t number = 1;
    while (number <= DRAW_PICTURES && taken[number]) number++;
    if (number > DRAW_PICTURES) {           /* cannot be: MAX_WINDOWS and the panels need fewer */
        draws = false;
        return false;
    }
    taken[number] = true;
    *p = (struct layer){ .number = number, .start = start, .w = w, .h = h };
    add(DRAW_NEW, (struct rect){ 0, 0, w, h })->picture = number;
    return true;
}

static bool cut(struct rect *r, struct rect to) {
    int right = r->x + r->w < to.x + to.w ? r->x + r->w : to.x + to.w;
    int low = r->y + r->h < to.y + to.h ? r->y + r->h : to.y + to.h;
    if (r->x < to.x) r->x = to.x;
    if (r->y < to.y) r->y = to.y;
    r->w = right - r->x;
    r->h = low - r->y;
    return r->w > 0 && r->h > 0;
}

void picture_paint(struct layer *p, struct rect part, paint_function *paint, const void *what) {
    size_t room = (size_t)screen.width * (size_t)screen.height;
    if (!is_there(p) || !cut(&part, (struct rect){ 0, 0, p->w, p->h })) return;
    for (int done = 0, h; done < part.h; done += h) {   /* as many rows at a time as there is room for */
        int most = (int)(room / (size_t)part.w);
        h = part.h - done < most ? part.h - done : most;
        size_t need = (size_t)part.w * (size_t)h;
        if (count == DISPLAY_DRAW_MAX || used + need > room) send();
        struct canvas on = { screen.pixels + used, part.w, h, part.w };
        canvas_clear(&on, 0, 0, part.w, h);
        canvas_set_alpha(true);
        painting = true;
        paint(&on, part.x, part.y + done, what);
        painting = false;
        canvas_set_alpha(false);
        struct display_draw *d = add(DRAW_UPLOAD, (struct rect){ part.x, part.y + done, part.w, h });
        d->picture = p->number;
        d->from = (uint32_t)used;
        d->pitch = (uint32_t)part.w;
        used += need;
    }
}

void paint_solid(struct canvas *on, int x, int y, const struct canvas *from) {
    struct rect r = { x, y, from->width, from->height };
    if (!cut(&r, (struct rect){ 0, 0, on->width, on->height })) return;
    for (int row = 0; row < r.h; row++) {
        const uint32_t *source = from->pixels + (size_t)(r.y - y + row) * (size_t)from->pitch + (r.x - x);
        uint32_t *p = on->pixels + (size_t)(r.y + row) * (size_t)on->pitch + r.x;
        for (int i = 0; i < r.w; i++) p[i] = source[i] | 0xFF000000;
    }
}

/* ---- What the card draws, inside r ---------------------------------------------------- */

void card_picture(const struct layer *p, int x, int y, struct rect r, int alpha) {
    struct rect at = { x, y, p->w, p->h };
    if (!is_there(p) || alpha <= 0 || !cut(&at, r)) return;
    struct display_draw *d = add(DRAW_PICTURE, at);
    d->picture = p->number;
    d->from_x = at.x - x;
    d->from_y = at.y - y;
    d->colour = (uint32_t)alpha << 24;
}

void card_fill(struct rect at, struct rect r, uint32_t colour) {
    if (cut(&at, r)) add(DRAW_FILL, at)->colour = colour | 0xFF000000;
}

void card_keep(struct rect at, struct rect r) {
    if (cut(&at, r)) add(DRAW_KEEP, at);
}

void card_back(struct rect at, struct rect r, int alpha) {
    if (cut(&at, r)) add(DRAW_BACK, at)->colour = (uint32_t)alpha << 24;
}

void card_glass(struct rect at, int radius, int tint) {
    struct rect seen = at;
    if (!cut(&seen, (struct rect){ 0, 0, screen.width, screen.height })) return;
    struct display_draw *d = add(DRAW_GLASS, at);
    d->colour = (uint32_t)tint << 24 | (theme()->panel & 0xFFFFFF);
    d->light = (uint32_t)SHEEN << 24 | (theme()->panel_edge & 0xFFFFFF);
    d->radius = (uint32_t)radius;
}

void card_show(const struct display_rect *part) {
    add(DRAW_SHOW, (struct rect){ part->x, part->y, part->width, part->height });
}

/* ---- Shadows ----------------------------------------------------------------------------- */

static void paint_shadow(struct canvas *on, int x, int y, const void *what) {
    const struct rect *r = what;
    struct rect s = with_shadow(*r);
    draw_shadow(on, *r, s.x + x, s.y + y);
}

void card_shadow(struct layer *p, struct rect of, struct rect r) {
    struct rect s = with_shadow(of);
    if (picture_size(p, s.w, s.h)) picture_paint(p, (struct rect){ 0, 0, s.w, s.h }, paint_shadow, &of);
    card_picture(p, s.x, s.y, r, 255);
}
