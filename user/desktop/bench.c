/* windows bench: how fast the desktop is drawn, by the CPU and by the graphics card, on this
   computer (docs/graphics.md). It draws with the same functions as always, but windows of its own, so
   that two computers draw the same. That takes some seconds, in which the desktop does nothing else. */
#include "desktop.h"

#define SCENE_US 600000             /* so long for each, */
#define SCENE_LEAST 3               /*   and at least so many frames */
#define SHOW_US 1000000
#define WINDOWS 3
#define SCENE_W 640                 /* the drawing area of one of those windows */
#define SCENE_H 400

static struct window *ours[WINDOWS];

/* A picture that is another one each time, with little work: it is not what we measure. */
static void paint(struct window *w, int turn) {
    for (int y = 0; y < SCENE_H; y++) {
        uint32_t colour = RGB((y + turn * 3) & 255, (y / 2 + turn) & 255, 160), *row = w->content.pixels + y * SCENE_W;
        for (int x = 0; x < SCENE_W; x++) row[x] = colour;
    }
}

static bool open_ours(void) {
    static const char *const titles[WINDOWS] = { "Benchmark 1", "Benchmark 2", "Benchmark 3" };
    for (int i = 0; i < WINDOWS; i++) {
        struct display_message m = { .x = 40 + 150 * i, .y = TOP_BAR + 10 + 70 * i, .width = SCENE_W, .height = SCENE_H,
                                     .version = DISPLAY_VERSION };
        strcpy(m.text, titles[i]);
        uint32_t *pixels = mmap(NULL, SCENE_W * SCENE_H * 4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (pixels == MAP_FAILED) return false;
        ours[i] = window_add(-1, &m, pixels);
        if (ours[i] == NULL) {
            munmap(pixels, SCENE_W * SCENE_H * 4);
            return false;
        }
        ours[i]->shown = 255;
        paint(ours[i], 40 * i);
    }
    return true;
}

static void all_of_it(int turn) {
    (void)turn;
    add_damage(0, 0, screen.width, screen.height);
}

static void one_moves(int turn) {
    int by = turn % 40;
    move_window(ours[1], 190 + 4 * (by < 20 ? by : 40 - by), TOP_BAR + 80 + 2 * (by < 20 ? by : 40 - by));
}

static void one_plays(int turn) {
    struct window *w = ours[WINDOWS - 1];
    struct rect c = content_rect(w);
    paint(w, turn);
    w->content_old = (struct rect){ 0, 0, c.w, c.h };
    damage_rect(c);
}

static void launcher_fades(int turn) {
    panel_fade(PANEL_LAUNCHER, 25 + 25 * (turn % 9));
}

static const struct { const char *what; void (*change)(int turn); } scenes[] = {
    { "The whole desktop, 3 windows", all_of_it },
    { "A window that moves", one_moves },
    { "A window with a new picture", one_plays },
    { "The launcher, fading in", launcher_fades },
};
#define SCENES ((int)(sizeof(scenes) / sizeof(scenes[0])))

/* Microseconds for a frame of each scene, and then how many whole ones show in a second.
   0: that could not be measured. */
static void measure(int64_t result[SCENES + 1]) {
    bool card = card_draws();
    all_of_it(0);
    compose_unseen();                           /* everything is where it belongs, such as in the card's memory */
    for (int i = 0; i < SCENES; i++) {
        int64_t sum = 0;
        int frames = 0;
        result[i] = 0;
        if (scenes[i].change == launcher_fades && !panel_fade(PANEL_LAUNCHER, 1)) continue;
        while (frames < SCENE_LEAST || sum < SCENE_US) {
            scenes[i].change(frames++);
            sum += compose_unseen();
        }
        if (scenes[i].change == launcher_fades) panel_fade(PANEL_LAUNCHER, 1);
        result[i] = sum / frames;
        all_of_it(0);
        compose_all();                          /* so that there is something to see */
    }
    int64_t start = now_us(), end = start;
    int frames = 0;
    for (; end - start < SHOW_US; end = now_us(), frames++) {
        one_moves(frames);
        all_of_it(frames);
        compose_all();
    }
    result[SCENES] = frames * (int64_t)1000000 / (end - start);
    if (card && !card_draws()) memset(result, 0, (SCENES + 1) * sizeof(result[0]));     /* it gave up */
}

static void put_ms(char *out, size_t size, int64_t us) {
    if (us) snprintf(out, size, "%ld.%02ld ms", us / 1000, us % 1000 / 10);
    else snprintf(out, size, "-");
}

bool bench(bool (*say)(void *to, const char *line), void *to) {
    int64_t by_cpu[SCENES + 1] = { 0 }, by_card[SCENES + 1] = { 0 };
    bool card, opened;
    char line[DISPLAY_TEXT_MAX], a[24], b[24], times[32];
    hide_popups();
    switcher_close();
    input_let_go();
    for (struct window *w = bottom; w; w = w->next) {
        w->aside = !w->minimised;
        w->minimised = true;                    /* nobody is told: it is back soon */
    }
    opened = open_ours();
    if (opened) {
        card_stop();
        measure(by_cpu);
    }
    compose_restart();
    card = card_draws();
    if (opened && card) measure(by_card);
    for (struct window *w = bottom; w; w = w->next) {
        if (w->aside) w->minimised = w->aside = false;
    }
    for (int i = 0; i < WINDOWS; i++) {
        if (ours[i] == NULL) continue;
        ours[i]->minimised = true;              /* no fading out */
        window_remove(ours[i]);
        ours[i] = NULL;
    }
    all_of_it(0);
    if (!opened) return say(to, "There is no memory for the benchmark's windows");

    snprintf(line, sizeof(line), "Drawing %d x %d pixels: the time for a frame", screen.width, screen.height);
    if (!say(to, line)) return false;
    snprintf(line, sizeof(line), "%-30s %12s %14s", "", "processor", "graphics card");
    if (!say(to, line)) return false;
    for (int i = 0; i < SCENES; i++) {
        put_ms(a, sizeof(a), by_cpu[i]);
        put_ms(b, sizeof(b), by_card[i]);
        times[0] = '\0';
        if (by_cpu[i] && by_card[i]) {
            int64_t parts = by_cpu[i] * 100 / by_card[i];
            snprintf(times, sizeof(times), "   %ld.%02ld times as fast", parts / 100, parts % 100);
        }
        snprintf(line, sizeof(line), "%-30s %12s %14s%s", scenes[i].what, a, b, times);
        if (!say(to, line)) return false;
    }
    snprintf(a, sizeof(a), "%ld", by_cpu[SCENES]);
    snprintf(b, sizeof(b), by_card[SCENES] ? "%ld" : "-", by_card[SCENES]);
    snprintf(line, sizeof(line), "%-30s %12s %14s", "Whole frames shown in a second", a, b);
    if (!say(to, line)) return false;
    if (card) return true;
    return say(to, "No graphics card draws here, or it was told not to (gfx draw off)");
}
