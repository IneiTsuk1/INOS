/* sketch: draw with the mouse in a window of its own (step 56).
   Left button draws, right button erases, keys 1 to 6 pick a colour,
   c clears, and the close box ends it. */
#include "gui.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"

#define W 480
#define H 320
#define BAR 32                      /* the colours along the top */

static uint32_t pixels[W * H];      /* our picture: in .bss, so it starts at 0 */
static const uint32_t colours[] = {
    RGB(0, 0, 0), RGB(230, 57, 70), RGB(244, 162, 97), RGB(42, 157, 143),
    RGB(69, 123, 157), RGB(131, 56, 236),
};
#define COLOURS (int)(sizeof(colours) / sizeof(colours[0]))

static struct picture p = { pixels, W, H };
static int chosen;

static void draw_bar(void) {
    fill(&p, 0, 0, W, BAR, theme()->face);
    for (int i = 0; i < COLOURS; i++) {
        if (i == chosen) fill(&p, 4 + i * 36, 2, 32, 28, theme()->ink);
        fill(&p, 7 + i * 36, 5, 26, 22, colours[i]);
    }
    struct canvas c = { pixels, W, H, W };
    font_draw(&c, 232, 8, "1-6: colour   c: clear", theme()->dim, 13);
}

static void clear(void) {
    fill(&p, 0, BAR, W, H - BAR, RGB(255, 255, 255));
}

int main(void) {
    int window = window_open(W, H, "Sketch");
    if (window < 0) {
        print_error("sketch: no desktop (type desktop first)\n");
        return 1;
    }
    draw_bar();
    clear();
    window_draw(window, pixels);

    int last_x = 0, last_y = 0, last_buttons = 0;
    for (;;) {
        struct window_event e;
        if (window_event(window, &e, 1000) != 1) continue;     /* nothing for a second */
        bool changed = false;
        /* Take every event that is waiting, then draw once. */
        do {
            if (e.type == EVENT_CLOSE) return 0;               /* ending closes the window */
            if (e.type == EVENT_KEY) {
                if (e.key >= '1' && e.key < '1' + COLOURS) chosen = e.key - '1';
                if (e.key == 'c') clear();
                draw_bar();
                changed = true;
            }
            if (e.type == EVENT_THEME) {
                draw_bar();
                changed = true;
            }
            if (e.type == EVENT_MOUSE) {
                bool pressed = (e.buttons & MOUSE_LEFT) && !(last_buttons & MOUSE_LEFT);
                if (pressed && e.y < BAR) {
                    int i = (e.x - 4) / 36;
                    if (e.x >= 4 && i < COLOURS) chosen = i;
                    draw_bar();
                    changed = true;
                } else if ((e.buttons & (MOUSE_LEFT | MOUSE_RIGHT)) && e.y >= BAR) {
                    bool erase = !(e.buttons & MOUSE_LEFT);
                    /* Join to the last point if the button was held there. */
                    bool joined = (last_buttons & e.buttons) && last_y >= BAR;
                    struct picture area = { pixels + BAR * W, W, H - BAR };   /* below the bar */
                    stroke(&area, joined ? last_x : e.x, (joined ? last_y : e.y) - BAR,
                           e.x, e.y - BAR, erase ? 10 : 3,
                           erase ? RGB(255, 255, 255) : colours[chosen]);
                    changed = true;
                }
                last_x = e.x;
                last_y = e.y;
                last_buttons = e.buttons;
            }
        } while (window_event(window, &e, 0) == 1);
        if (changed) window_draw(window, pixels);
    }
}
