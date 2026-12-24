/* bounce: balls bouncing in a window of their own (step 56). Start a few:
   each is its own program, and the CPUs share the work. Space adds a
   ball; the close box ends it. */
#include "gui.h"

#define W 320
#define H 240
#define MAX_BALLS 12

static uint32_t pixels[W * H];
static struct picture p = { pixels, W, H };

struct ball { int x, y, dx, dy, r; uint32_t colour; };
static struct ball balls[MAX_BALLS];
static int count;
static uint64_t seed;

/* A small pseudo-random number generator (xorshift): good enough for colours. */
static uint32_t random(void) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (uint32_t)seed;
}

static void add_ball(void) {
    if (count == MAX_BALLS) return;
    struct ball *b = &balls[count++];
    b->r = 8 + random() % 12;
    b->x = b->r + random() % (W - 2 * b->r);
    b->y = b->r + random() % (H - 30 - 2 * b->r);
    b->dx = 1 + random() % 4;
    b->dy = 1 + random() % 4;
    b->colour = RGB(64 + random() % 192, 64 + random() % 192, 64 + random() % 192);
}

int main(void) {
    int window = window_open(W, H, "Bounce");
    if (window < 0) {
        print_error("bounce: no desktop (type desktop first)\n");
        return 1;
    }
    seed = uptime() * 2654435761u + (uint64_t)getpid();    /* differs for each copy */
    for (int i = 0; i < 3; i++) add_ball();

    uint64_t frames = 0, started = uptime();
    char line[40];
    for (;;) {
        struct window_event e;
        bool drawn = frames > 0;
        while (drawn && window_event(window, &e, 2000) == 1) {  /* until it is time for the next picture */
            if (e.type == EVENT_CLOSE) return 0;
            if (e.type == EVENT_FRAME) break;
            if (e.type == EVENT_KEY && e.key == ' ') add_ball();
        }
        fill(&p, 0, 0, W, H, RGB(15, 23, 42));
        for (int i = 0; i < count; i++) {
            struct ball *b = &balls[i];
            b->x += b->dx;
            b->y += b->dy;
            if (b->x < b->r || b->x >= W - b->r) b->dx = -b->dx;
            if (b->y < b->r || b->y >= H - 24 - b->r) b->dy = -b->dy;
            disc(&p, b->x, b->y, b->r, b->colour);
        }
        /* "N balls, F frames a second" along the bottom. */
        frames++;
        uint64_t seconds = (uptime() - started) / 1000;
        uint64_t rate = seconds ? frames / seconds : 0;
        int at = 0;
        line[at++] = (char)('0' + count / 10 % 10);
        line[at++] = (char)('0' + count % 10);
        const char *words = " balls, space adds one   fps ";
        while (*words) line[at++] = *words++;
        line[at++] = (char)('0' + rate / 10 % 10);
        line[at++] = (char)('0' + rate % 10);
        line[at] = '\0';
        fill(&p, 0, H - 24, W, 24, RGB(30, 41, 59));
        text(&p, 8, H - 20, line, RGB(203, 213, 225));
        window_draw(window, pixels);
        window_frame(window);
    }
}
