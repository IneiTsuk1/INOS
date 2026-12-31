/* What comes fades in, and what goes fades out. Only the picture does: a
   window that opens has the mouse and the keys at once, and one that closed
   is gone. What is left of it is a ghost, a copy of how it looked. */
#include "desktop.h"
#include "settings.h"

#define FADE_US   150000
#define LONG_US   33000             /* a slow frame does not make a jump */
#define MOST      6                 /* ghosts */

static struct window *ghosts[MOST];     /* `shown` goes down to 0 */
static int ghost_count;
static bool on;

void animate_setting(void) {
    on = !login_screen && setting_is_on(DESKTOP_FILE, "animations", true);
}

int fade_from(void) {
    return on ? 0 : 255;
}

void animate_open(struct window *w) {
    w->shown = fade_from();
}

void animate_close(struct window *w) {
    if (!on || hidden(w) || quitting() || ghost_count == MOST) return;
    struct window *g = malloc(sizeof(*g));
    size_t bytes = (size_t)w->content.width * (size_t)w->content.height * 4;
    uint32_t *pixels = malloc(bytes);
    if (g == NULL || pixels == NULL) {          /* then it goes at once */
        free(g);
        free(pixels);
        return;
    }
    memcpy(pixels, w->content.pixels, bytes);
    *g = *w;
    g->content.pixels = pixels;
    w->picture = (struct layer){ 0 };         /* the ghost has it now */
    ghosts[ghost_count++] = g;
}

static void drop_ghost(int i) {
    picture_free(&ghosts[i]->picture);
    free(ghosts[i]->content.pixels);
    free(ghosts[i]);
    ghosts[i] = ghosts[--ghost_count];
}

bool animating(void) {
    for (struct window *w = bottom; w; w = w->next) if (w->shown < 255 && !hidden(w)) return true;
    return ghost_count > 0 || panels_moving();
}

void animate(int64_t now) {
    static int64_t last;
    int64_t past = now - last;
    last = now;
    if (!animating()) return;
    int step = (int)((past > LONG_US ? LONG_US : past) * 255 / FADE_US) + 1;
    for (struct window *w = bottom; w; w = w->next) {
        if (w->shown == 255) continue;
        w->shown = w->shown + step < 255 ? w->shown + step : 255;
        if (!hidden(w)) damage_window(w);
    }
    for (int i = ghost_count - 1; i >= 0; i--) {
        damage_window(ghosts[i]);
        ghosts[i]->shown -= step;
        if (ghosts[i]->shown <= 0) drop_ghost(i);
    }
    panels_move(step);
}

struct window *ghost(int i) {
    return i < ghost_count ? ghosts[i] : NULL;
}

/* ---- Drawing something that is partly there ------------------------------------------ */

static struct canvas behind;        /* what was on the canvas before it */

void fade_begin(const struct canvas *view, int shown) {
    static size_t room;
    size_t need = (size_t)view->width * (size_t)view->height;
    if (shown >= 255) return;
    if (need > room) {
        free(behind.pixels);
        behind.pixels = malloc(need * 4);
        room = behind.pixels ? need : 0;
    }
    behind = (struct canvas){ behind.pixels, view->width, view->height, view->width };
    if (behind.pixels) canvas_blit(&behind, 0, 0, view);
}

void fade_end(struct canvas *view, int shown) {
    if (shown < 255 && behind.pixels) canvas_mix(view, &behind, 255 - shown);
}
