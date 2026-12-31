#include "gfx.h"
#include "shell.h"
#include "keyboard.h"
#include "mouse.h"
#include "bmp.h"
#include "init.h"
#include "heap.h"
#include "vfs.h"
#include "path.h"
#include "print.h"
#include "random.h"
#include "string.h"
#include "thread.h"
#include "timer.h"

#define BACKGROUND RGB(16, 24, 48)

/* Wait until a key is pressed, without taking it from anyone but us. */
static void wait_for_key(void) {
    while (keyboard_poll() < 0) thread_sleep(20);
}

/* gfx: draw a still picture of what gfx.c can do, until a key is pressed. */
static void picture(struct canvas *c) {
    gfx_fill(c, 0, 0, c->width, c->height, BACKGROUND);
    gfx_text(c, 40, 24, "Drawing with a back buffer", RGB(255, 255, 255), 2);
    gfx_text(c, 40, 66, "Press any key to go back to the shell", RGB(150, 160, 190), 1);

    /* A fan of lines, from one corner of a square. */
    for (int i = 0; i <= 16; i++) {
        gfx_line(c, 60, 440, 60 + i * 20, 120, RGB(80 + i * 10, 200, 255 - i * 10));
        gfx_line(c, 60, 440, 380, 120 + i * 20, RGB(255 - i * 10, 120 + i * 8, 90));
    }

    /* Filled and outlined rectangles and circles. */
    gfx_fill(c, 440, 130, 200, 120, RGB(220, 60, 60));
    gfx_fill(c, 500, 180, 200, 120, RGB(60, 200, 120));
    gfx_fill(c, 560, 230, 200, 120, RGB(60, 120, 230));
    for (int r = 20; r <= 140; r += 20) gfx_circle(c, 960, 300, r, RGB(255, 200, 60), false);
    gfx_circle(c, 960, 300, 12, RGB(255, 255, 255), true);

    /* Text at three sizes. Only the letters are drawn: the stripes show through. */
    for (int i = 0; i < 6; i++) gfx_fill(c, 40, 500 + i * 40, 1200, 20, RGB(40, 50, 90));
    gfx_text(c, 60, 510, "Small text, scale 1", RGB(255, 255, 255), 1);
    gfx_text(c, 60, 560, "Bigger text, scale 2", RGB(255, 255, 255), 2);
    gfx_text(c, 60, 620, "Big text, scale 4", RGB(255, 220, 120), 4);
    gfx_present_all();
}

/* gfx balls [N] [dirty]: bounce N balls for 5 seconds as fast as we can.
   Each frame erases the balls, moves them and draws them again in the back
   buffer, then copies it to the screen: all of it, or with "dirty" only
   the rectangles that changed. */
#define MAX_BALLS 64
#define RADIUS 20

struct ball { int x, y, dx, dy; uint32_t colour; };

static void bounce(struct canvas *c, int count, bool dirty, uint64_t *frames, uint64_t *ticks) {
    struct ball balls[MAX_BALLS];
    for (int i = 0; i < count; i++) {
        uint64_t r = random_u64();
        balls[i].x = RADIUS + (int)(r % (uint64_t)(c->width - 2 * RADIUS));
        balls[i].y = 100 + RADIUS + (int)((r >> 16) % (uint64_t)(c->height - 100 - 2 * RADIUS));
        balls[i].dx = (int)((r >> 32) % 4) + 1;               /* 1 to 4 pixels a frame */
        balls[i].dy = (int)((r >> 40) % 4) + 1;
        if (r & (1ull << 62)) balls[i].dx = -balls[i].dx;
        if (r & (1ull << 63)) balls[i].dy = -balls[i].dy;
        balls[i].colour = RGB(80 + (r >> 48) % 176, 80 + (r >> 56) % 176, 200);
    }
    gfx_fill(c, 0, 0, c->width, c->height, BACKGROUND);
    gfx_text(c, 20, 20, dirty ? "Copying only what changed" : "Copying the whole screen",
             RGB(255, 255, 255), 2);
    gfx_present_all();

    uint64_t start = timer_ticks(), n = 0;
    while (timer_ticks() - start < 500 && keyboard_poll() < 0) {      /* 5 seconds */
        for (int i = 0; i < count; i++) {
            struct ball *b = &balls[i];
            int old_x = b->x, old_y = b->y;
            gfx_fill(c, old_x - RADIUS, old_y - RADIUS, 2 * RADIUS + 1, 2 * RADIUS + 1, BACKGROUND);
            b->x += b->dx;
            b->y += b->dy;
            if (b->x < RADIUS || b->x >= c->width - RADIUS) b->dx = -b->dx;
            if (b->y < 100 + RADIUS || b->y >= c->height - RADIUS) b->dy = -b->dy;
            gfx_circle(c, b->x, b->y, RADIUS, b->colour, true);
            if (dirty) {
                /* The old place and the new one, as one rectangle: a
                   ball moves at most 4 pixels, so they overlap. */
                int left = (old_x < b->x ? old_x : b->x) - RADIUS;
                int top = (old_y < b->y ? old_y : b->y) - RADIUS;
                int dx = b->dx < 0 ? -b->dx : b->dx, dy = b->dy < 0 ? -b->dy : b->dy;
                gfx_present(left, top, 2 * RADIUS + 1 + dx, 2 * RADIUS + 1 + dy);
            }
        }
        if (!dirty) gfx_present_all();
        n++;
    }
    *frames = n;
    *ticks = timer_ticks() - start;
}

static void cmd_gfx(int argc, char **argv) {
    int count = 0;
    bool dirty = false;
    if (argc == 2 && strcmp(argv[1], "info") == 0) {
        gfx_info();
        return;
    }
    if (argc == 2 && strcmp(argv[1], "stats") == 0) {
        char *args[] = { "run", "windows", "stats" };
        shell_run_program(3, args);
        return;
    }
    if (argc == 3 && strcmp(argv[1], "draw") == 0 && (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
        bool on = argv[2][1] == 'n';
        if (gfx_allow_drawing(on)) kprintf("The %s draws the desktop now.\n", on ? "graphics card" : "CPU");
        else kprintf("No graphics card in use can draw.\n");
        return;
    }
    if (argc >= 2) {
        if (strcmp(argv[1], "balls") != 0) {
            shell_usage(argv[0]);
            return;
        }
        count = 10;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "dirty") == 0) {
                dirty = true;
            } else if (argv[i][0] >= '1' && argv[i][0] <= '9') {
                count = 0;
                for (const char *p = argv[i]; *p >= '0' && *p <= '9'; p++) count = count * 10 + (*p - '0');
                if (count > MAX_BALLS) count = MAX_BALLS;
            } else {
                shell_usage(argv[0]);
                return;
            }
        }
    }

    struct canvas *c = gfx_begin();
    if (c == NULL) {
        shell_error("gfx: no screen, or it is in use, or no memory for a back buffer\n");
        return;
    }
    if (count == 0) {
        picture(c);
        wait_for_key();
        gfx_end();
        return;
    }
    uint64_t frames, ticks;
    bounce(c, count, dirty, &frames, &ticks);
    gfx_end();
    if (ticks == 0) ticks = 1;
    kprintf("%lu frames in %lu.%02lu s: %lu frames a second, copying %s\n", frames,
            ticks / 100, ticks % 100, frames * 100 / ticks,
            dirty ? "only what changed" : "the whole screen each frame");
}

/* ---- paint: draw with the mouse (step 53) ------------------------------- */

#define BAR 48                      /* the palette bar at the top */
static const uint32_t palette[] = {
    RGB(0, 0, 0), RGB(230, 57, 70), RGB(244, 162, 97), RGB(233, 196, 106),
    RGB(42, 157, 143), RGB(69, 123, 157), RGB(131, 56, 236), RGB(255, 255, 255),
};
#define COLOURS (int)(sizeof(palette) / sizeof(palette[0]))

static void draw_bar(struct canvas *c, int chosen) {
    gfx_fill(c, 0, 0, c->width, BAR, RGB(40, 44, 52));
    for (int i = 0; i < COLOURS; i++) {
        if (i == chosen) gfx_fill(c, 6 + i * 44, 4, 44, 40, RGB(255, 255, 255));
        gfx_fill(c, 10 + i * 44, 8, 36, 32, palette[i]);
    }
    gfx_text(c, 380, 16, "Left button: draw   Right: erase   C: clear   Esc: quit",
             RGB(220, 220, 220), 1);
    gfx_present(0, 0, c->width, BAR);
}

/* A line of filled circles: Bresenham's line again, with a brush. */
static void brush_line(struct canvas *c, int x0, int y0, int x1, int y1, int r, uint32_t colour) {
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int error = dx + dy;
    for (;;) {
        gfx_circle(c, x0, y0, r, colour, true);
        if (x0 == x1 && y0 == y1) break;
        int twice = 2 * error;
        if (twice >= dy) { error += dy; x0 += sx; }
        if (twice <= dx) { error += dx; y0 += sy; }
    }
}

static void cmd_paint(int argc, char **argv) {
    (void)argc; (void)argv;
    struct canvas *screen = gfx_begin();
    if (screen == NULL) {
        shell_error("paint: no screen, or it is in use\n");
        return;
    }
    /* The drawing area: the screen below the bar. It is a canvas of its
       own that shares the screen's pixels: it starts BAR rows further in,
       and keeps the same pitch. Clipping to it keeps paint off the bar. */
    struct canvas area = {
        .pixels = screen->pixels + (size_t)BAR * screen->pitch,
        .width = screen->width, .height = screen->height - BAR, .pitch = screen->pitch,
    };
    int chosen = 0;
    draw_bar(screen, chosen);
    gfx_fill(&area, 0, 0, area.width, area.height, RGB(255, 255, 255));
    gfx_present_all();

    struct mouse_event e, last = { -1, -1, 0, 0 };
    uint64_t packets = 0;
    for (;;) {
        int key = keyboard_poll();
        if (key == 27) break;                               /* Esc */
        if (key == 'c' || key == 'C') {
            gfx_fill(&area, 0, 0, area.width, area.height, RGB(255, 255, 255));
            gfx_present(0, BAR, area.width, area.height);
        }
        while (mouse_poll(&e)) {
            packets++;
            bool left_pressed = (e.buttons & MOUSE_LEFT) && !(last.buttons & MOUSE_LEFT);
            if (left_pressed && e.y < BAR) {                /* a click on the palette */
                int i = (e.x - 6) / 44;
                if (e.x >= 6 && i < COLOURS) {
                    chosen = i;
                    draw_bar(screen, chosen);
                }
            } else if ((e.buttons & (MOUSE_LEFT | MOUSE_RIGHT)) && e.y >= BAR) {
                bool erase = !(e.buttons & MOUSE_LEFT);
                int r = erase ? 12 : 3;
                uint32_t colour = erase ? RGB(255, 255, 255) : palette[chosen];
                /* Join to where the mouse was if the button was already down
                   there, so a fast stroke is a line, not a row of dots. */
                bool joined = (last.buttons & e.buttons) && last.y >= BAR;
                int from_x = joined ? last.x : e.x, from_y = joined ? last.y : e.y;
                brush_line(&area, from_x, from_y - BAR, e.x, e.y - BAR, r, colour);
                int left = (from_x < e.x ? from_x : e.x) - r;
                int top = (from_y < e.y ? from_y : e.y) - r;
                int w = (from_x > e.x ? from_x - e.x : e.x - from_x) + 2 * r + 1;
                int h = (from_y > e.y ? from_y - e.y : e.y - from_y) + 2 * r + 1;
                if (top < BAR) { h -= BAR - top; top = BAR; }   /* never over the bar */
                gfx_present(left, top, w, h);
            }
            last = e;
            gfx_cursor(e.x, e.y, true);
        }
        thread_sleep(10);                                   /* look again in 10 ms */
    }
    gfx_end();
    kprintf("paint: %lu mouse packets\n", packets);
}

/* ---- view: show pictures (step 54) -------------------------------------- */

#define MAX_PICTURES 4

/* Read a .bmp file into a canvas. Prints why not, and returns false. */
static bool load_picture(const char *name, struct canvas *out) {
    char path[PATH_MAX];
    struct vfs_node node;
    if (!shell_path(name, path)) return false;
    if (!vfs_find(path, &node) || node.is_directory) {
        shell_error("view: %s: no such file\n", name);
        return false;
    }
    uint8_t *file = vfs_read_file(&node);
    if (file == NULL) {
        shell_error("view: %s: cannot read it\n", name);
        return false;
    }
    const char *problem = bmp_load(file, node.size, out);
    kfree(file);
    if (problem) shell_error("view: %s: %s\n", name, problem);
    return problem == NULL;
}

/* Add `text` at caption[at], cut short to fit `size` bytes with its '\0'.
   Returns where the next text goes. */
static size_t append(char *caption, size_t size, size_t at, const char *text) {
    while (*text && at + 1 < size) caption[at++] = *text++;
    caption[at] = '\0';
    return at;
}

/* view FILE...: show each picture in the middle of the screen, the later
   ones on top of the earlier ones, mixed by their alpha. */
static void cmd_view(int argc, char **argv) {
    if (argc < 2 || argc > 1 + MAX_PICTURES) {
        shell_usage(argv[0]);
        return;
    }
    struct canvas pictures[MAX_PICTURES];
    int count = 0;
    for (int i = 1; i < argc; i++) {
        if (!load_picture(argv[i], &pictures[count])) break;
        count++;
    }
    struct canvas *c = count == argc - 1 ? gfx_begin() : NULL;
    if (c != NULL) {
        /* A grey chequerboard, as paint programs use, shows where a
           picture is see-through. */
        for (int y = 0; y < c->height; y += 16) {
            for (int x = 0; x < c->width; x += 16) {
                bool dark = ((x + y) / 16) % 2;
                gfx_fill(c, x, y, 16, 16, dark ? RGB(90, 90, 90) : RGB(130, 130, 130));
            }
        }
        /* Make the first picture as big as fits, up to 4 times; the
           others get the same zoom, so their sizes still compare. */
        int room_w = c->width - 80, room_h = c->height - 120, zoom = 4;
        while (zoom > 1 && (pictures[0].width * zoom > room_w || pictures[0].height * zoom > room_h)) zoom--;
        for (int i = 0; i < count; i++) {
            int w = pictures[i].width * zoom, h = pictures[i].height * zoom;
            if (w > room_w) { h = (int)((int64_t)h * room_w / w); w = room_w; }   /* still too big: shrink */
            if (h > room_h) { w = (int)((int64_t)w * room_h / h); h = room_h; }
            gfx_image(c, (c->width - w) / 2, (c->height - 40 - h) / 2, w, h, &pictures[i]);
        }
        /* A caption on a see-through black bar. */
        char caption[100];
        size_t at = 0;
        for (int i = 1; i < argc; i++) {
            at = append(caption, sizeof(caption), at, argv[i]);
            at = append(caption, sizeof(caption), at, "  ");
        }
        if (zoom > 1) {
            char shown[] = "shown 2x   ";
            shown[6] = (char)('0' + zoom);
            at = append(caption, sizeof(caption), at, shown);
        }
        append(caption, sizeof(caption), at, "Esc: back");
        gfx_fill_alpha(c, 0, c->height - 40, c->width, 40, RGB(0, 0, 0), 160);
        gfx_text(c, 16, c->height - 28, caption, RGB(255, 255, 255), 1);
        gfx_present_all();
        while (keyboard_poll() != 27) thread_sleep(20);
        gfx_end();
    } else if (count == argc - 1) {
        shell_error("view: no screen, or it is in use\n");
    }
    for (int i = 0; i < count; i++) kfree(pictures[i].pixels);
}

/* ---- desktop: windows ------------------------------------------ */

/* desktop [USER]: end the session manager (and the desktop with it), or
   start it: with the login screen, or straight as USER. This is the
   machine's root console, so that needs no password. */
static void cmd_desktop(int argc, char **argv) {
    if (argc > 2) {
        shell_usage(argv[0]);
        return;
    }
    if (init_desktop_running()) {
        char *stop[] = { "run", "service", "stop", "session" };
        shell_run_program(4, stop);     /* the shell goes back to the screen */
        if (!init_desktop_running()) kprintf("The desktop has ended.\n");
        return;
    }
    char *start[] = { "run", "service", "start", "session", argv[1] };
    shell_run_program(3 + argc, start);
    if (!init_wait_desktop(5000)) shell_error("desktop: it did not start, or the screen is in use\n");
}

/* windows ...: /bin/windows, which asks the display server. A command here
   too, since the shell's other window commands always were. */
static void cmd_windows(int argc, char **argv) {
    shell_run_same(argc, argv);
}

const struct command gfx_commands[] = {
    { "gfx", "gfx [info | stats | draw on|off | balls [N] [dirty]]", "draw shapes, bounce N balls and count frames, show the screen's size and caching, or the desktop's frame rate and draw time, or let the graphics card or the CPU draw the desktop", NEEDS_NOTHING, cmd_gfx },
    { "paint", "paint",             "draw with the mouse",                      NEEDS_NOTHING, cmd_paint },
    { "view",  "view FILE...",      "show .bmp pictures, one on top of another", NEEDS_FILES,  cmd_view },
    { "desktop", "desktop [USER]",  "start the desktop, with the login screen or as USER, or leave it", NEEDS_FILES, cmd_desktop },
    { "windows", "windows [minimise|maximise|left|right|restore|raise W | move W X Y | resize W WIDTH HEIGHT | workspace N [W]]", "list the desktop's windows, or manage one by number or title", NEEDS_FILES | READS_INPUT, cmd_windows },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
