/* Skylands: how fast is this computer at drawing in 3D? A flight of a minute over floating
   islands, from an afternoon to a night with northern lights. The flight takes as long on every
   computer; a faster one draws more pictures on the way.

     main.c      this: the window, the flight, the result
     scene.c     the islands and the camera; build.c makes their shapes
     render.c    from triangles to pixels; shade.c, the light; pool.c, the threads

   Without a window: `skylands measure [QUALITY [WIDTHxHEIGHT [THREADS]]]` draws the same
   few pictures each time and says how long they took. `skylands check` looks whether one thread
   and several draw the same. */
#include "libc.h"
#include "canvas.h"
#include "font.h"
#include "machine.h"
#include "pool.h"
#include "render.h"
#include "scene.h"
#include "settings.h"
#include "theme.h"
#include "ui.h"

#define W        700                    /* the first window */
#define HERO_H   240
#define PAD      16
#define ROW_Y    (HERO_H + PAD)
#define RESULT_Y (ROW_Y + 68)
#define RESULT_H 178
#define H        (RESULT_Y + RESULT_H + PAD)
#define MOST_TIMES 65536                /* pictures whose time is kept: 1000 a second */

static const char *const quality_names[] = { "Low", "Medium", "High" };
static const struct quality qualities[] = {
    { .shadows = 0,    .samples = 1, .relief = false, .cloud_layers = 1, .aurora_steps = 0 },
    { .shadows = 1024, .samples = 1, .relief = true,  .cloud_layers = 2, .aurora_steps = 6 },
    { .shadows = 2048, .samples = 2, .relief = true,  .cloud_layers = 3, .aurora_steps = 12 },
};
static const char *const size_names[] = { "640 x 360", "800 x 450", "960 x 540", "1280 x 720", "1600 x 900", "1920 x 1080" };
static const struct { int w, h; } sizes[] = { { 640, 360 }, { 800, 450 }, { 960, 540 }, { 1280, 720 }, { 1600, 900 }, { 1920, 1080 } };
static const char *const thread_names[] = { "All of them", "Only one" };
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* All that a flight needs. */
struct flight {
    int quality, width, height;
    struct scene *scene;
    struct pool *pool;
    struct renderer *renderer;
    uint32_t *picture;
};

struct result {
    bool there;
    int quality, size, threads;
    int pictures;
    double seconds;
    int part_pictures[SCENE_PARTS];
    double part_seconds[SCENE_PARTS];
    double slowest;                     /* frames a second, in the slowest hundredth of them */
    double before;                      /* the average the last time with the same settings; 0: none */
};

static struct machine_info machine;
static struct result result;
static float times[MOST_TIMES];
static struct canvas hero;
static const char *problem;             /* what to say in the place of a result, or NULL */

static void draw_hero(struct canvas *c, const struct ui_widget *w);
static void draw_result(struct canvas *c, const struct ui_widget *w);
static struct ui ui;
static struct ui_widget view = UI_DRAWING_INIT(draw_hero), outcome = UI_DRAWING_INIT(draw_result),
                        quality_label = UI_LABEL_INIT("Quality"), size_label = UI_LABEL_INIT("Size"), threads_label = UI_LABEL_INIT("Processors"),
                        quality = UI_CHOICE_INIT(quality_names, COUNT(quality_names)), size = UI_CHOICE_INIT(size_names, COUNT(size_names)),
                        threads = UI_CHOICE_INIT(thread_names, COUNT(thread_names)), start = UI_BUTTON_INIT("Start"), copy = UI_BUTTON_INIT("Copy");

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void flight_end(struct flight *f) {
    render_free(f->renderer);
    pool_free(f->pool);
    scene_free(f->scene);
    free(f->picture);
    memset(f, 0, sizeof(*f));
}

static bool flight_begin(struct flight *f, int how, int width, int height, int workers) {
    *f = (struct flight){ .quality = how, .width = width, .height = height };
    f->scene = scene_new(how);
    f->pool = f->scene ? pool_new(workers) : NULL;
    f->renderer = f->pool ? render_new(width, height, &qualities[how], f->pool) : NULL;
    f->picture = f->renderer ? malloc((size_t)width * (size_t)height * sizeof(uint32_t)) : NULL;
    if (f->picture) return true;
    flight_end(f);
    return false;
}

static bool flight_draw(struct flight *f, float seconds, struct render_counts *counts) {
    struct view v;
    const struct draw *draws;
    int count;
    scene_at(f->scene, seconds, &v, &draws, &count);
    return render_frame(f->renderer, &v, draws, count, f->picture, f->width, counts);
}

/* ---- The flight ------------------------------------------------------------------------- */

static double average(const struct result *r) {
    return r->seconds > 0 ? r->pictures / r->seconds : 0;
}
static int score(const struct result *r) {
    return (int)(average(r) * 10 + 0.5);
}

/* Over the picture, at its top left. */
static void draw_figures(struct canvas *c, double fps, float seconds, const struct render_counts *counts) {
    char text[64];
    int part = (int)(seconds / SCENE_PART_SECONDS);
    if (part >= SCENE_PARTS) part = SCENE_PARTS - 1;
    for (int i = 0; i < 2; i++) {               /* dark below, so that it can be read on clouds too */
        struct canvas at = canvas_part(c, 12 + !i, 10 + !i, c->width - 13, c->height - 11);
        uint32_t ink = i ? RGB(255, 255, 255) : RGB(0, 0, 0);
        snprintf(text, sizeof(text), "%.1f", fps);
        font_draw(&at, 0, 0, text, ink, 30);
        font_draw(&at, font_width(text, 30) + 6, 15, "frames a second", ink, 13);
        snprintf(text, sizeof(text), "%s   %d thousand triangles", scene_part_name(part), (counts->triangles + 500) / 1000);
        font_draw(&at, 0, 38, text, ink, 13);
    }
    int along = (int)((float)c->width * seconds / SCENE_SECONDS);
    canvas_fill_alpha(c, 0, c->height - 4, c->width, 4, RGB(0, 0, 0), 110);
    canvas_fill(c, 0, c->height - 4, along, 4, theme()->accent);
}

static int slower_first(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* What the settings say under which name; a result is only compared with the same ones. */
static void setting_name(const struct result *r, char *name, size_t room) {
    snprintf(name, room, "last-%d-%d-%d", r->quality, sizes[r->size].h, r->threads);
}

static void remember(struct result *r) {
    char name[32], text[24];
    int count = r->pictures < MOST_TIMES ? r->pictures : MOST_TIMES, hundredth = count > 100 ? count / 100 : 1;
    double sum = 0;
    qsort(times, (size_t)count, sizeof(times[0]), slower_first);
    for (int i = 0; i < hundredth; i++) sum += times[i];
    r->slowest = sum > 0 ? hundredth / sum : 0;
    setting_name(r, name, sizeof(name));
    if (app_setting_get(name, text, sizeof(text))) r->before = strtod(text, NULL);
    snprintf(text, sizeof(text), "%.2f", average(r));
    app_setting_set(name, text);                /* without a place for it: then there is no comparison */
    r->there = true;
}

/* Fly, in a window of its own. The renderer goes as fast as it can. The desktop shows at most 60
   frames a second, so it gets the newest one whenever it is ready for one. NULL, or what went wrong. */
static const char *fly(struct flight *f, struct result *r) {
    struct render_counts counts = { 0, 0 };
    int window = window_create(f->width, f->height, "Skylands", 0);
    uint32_t *pixels = window < 0 ? NULL : window_map(window, f->width, f->height);
    if (pixels == NULL) {
        if (window >= 0) window_close(window);
        return "There is no room for the window.";
    }
    struct canvas shown = { pixels, f->width, f->height, f->width };
    const char *wrong = NULL;
    bool ready = true, figures = true, stop = false;
    double fps = 0, counted_from, begin, last;
    int counted = 0;
    for (int i = 0; i < 2 && wrong == NULL; i++) {      /* the first ones ask for memory: they do not count */
        if (!flight_draw(f, 0, &counts)) wrong = "There is not enough memory.";
    }
    begin = last = counted_from = now();
    while (wrong == NULL) {
        struct window_event e;
        while (window_event(window, &e, 0) == 1) {
            if (e.type == EVENT_CLOSE || (e.type == EVENT_KEY && e.key == 27)) stop = true;
            if (e.type == EVENT_KEY && (e.key == 'h' || e.key == 'H')) figures = !figures;
            if (e.type == EVENT_FRAME) ready = true;
        }
        float seconds = (float)(last - begin);
        if (stop || seconds >= SCENE_SECONDS) break;
        if (!flight_draw(f, seconds, &counts)) {
            wrong = "There is not enough memory.";
            break;
        }
        if (ready) {
            memcpy(pixels, f->picture, (size_t)f->width * (size_t)f->height * sizeof(uint32_t));
            if (figures) draw_figures(&shown, fps, seconds, &counts);
            if (window_update(window, 0, 0, f->width, f->height) < 0 || window_frame(window) < 0) stop = true;
            ready = false;
        }
        double at = now();
        int part = (int)(seconds / SCENE_PART_SECONDS);
        if (r->pictures < MOST_TIMES) times[r->pictures] = (float)(at - last);
        r->pictures++;
        r->part_pictures[part]++;
        r->part_seconds[part] += at - last;
        last = at;
        r->seconds = last - begin;
        counted++;
        if (at - counted_from >= 0.5) {
            fps = counted / (at - counted_from);
            counted = 0;
            counted_from = at;
        }
    }
    window_unmap(pixels, f->width, f->height);
    window_close(window);
    if (wrong) return wrong;
    return stop ? "The flight was stopped, so there is no result." : NULL;
}

static void run(void) {
    struct flight f;
    struct result r = { .quality = quality.selected, .size = size.selected, .threads = threads.selected };
    problem = NULL;
    if (!flight_begin(&f, r.quality, sizes[r.size].w, sizes[r.size].h, r.threads ? 1 : machine.cpus)) {
        problem = "There is not enough memory.";
    } else {
        problem = fly(&f, &r);
        flight_end(&f);
    }
    if (problem) r.there = false;
    else remember(&r);
    result = r;
}

/* ---- The first window --------------------------------------------------------------------- */

/* A picture of the scene, drawn once. Without memory for it there is only a colour. */
static void make_hero(void) {
    struct flight f;
    struct render_counts counts;
    if (!flight_begin(&f, 1, W, HERO_H, machine.cpus)) return;
    if (flight_draw(&f, 7, &counts)) {
        hero = (struct canvas){ f.picture, W, HERO_H, W };
        f.picture = NULL;
    }
    flight_end(&f);
}

static void draw_hero(struct canvas *c, const struct ui_widget *w) {
    (void)w;
    if (hero.pixels) canvas_blit(c, 0, 0, &hero);
    else canvas_fill(c, 0, 0, c->width, c->height, RGB(92, 132, 170));
    for (int i = 0; i < 2; i++) {
        uint32_t ink = i ? RGB(255, 255, 255) : RGB(20, 40, 64);
        font_draw(c, PAD + 4 + !i, 12 + !i, "Skylands", ink, 34);
        font_draw(c, PAD + 6 + !i, 56 + !i, "3D benchmark", ink, 14);
    }
}

static void draw_result(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    const struct result *r = &result;
    char text[120];
    (void)w;
    canvas_fill(c, 0, 0, c->width, c->height, th->face);
    canvas_round(c, 0, 0, c->width, c->height, 10, th->card, 255);
    if (!r->there) {
        font_draw(c, 18, 16, problem ? problem : "Fly over the islands for a minute, and see how fast this computer draws them.", th->ink, 14);
        font_draw(c, 18, 44, "The processor does all of the drawing, not the graphics card.", th->dim, 13);
        font_draw(c, 18, 64, "Esc stops the flight, and H hides the figures.", th->dim, 13);
        snprintf(text, sizeof(text), "%s, %d processor%s", machine.processor[0] ? machine.processor : "This computer", machine.cpus,
                 machine.cpus == 1 ? "" : "s");
        font_draw_in(c, 18, c->height - 34, c->width - 36, text, th->dim, 13);
        return;
    }
    font_draw(c, 18, 12, "Score", th->dim, 13);
    snprintf(text, sizeof(text), "%d", score(r));
    font_draw(c, 18, 28, text, th->accent, 40);
    snprintf(text, sizeof(text), "%.1f frames a second", average(r));
    font_draw(c, 18, 84, text, th->ink, 14);
    snprintf(text, sizeof(text), "%.1f in the slowest 1%%", r->slowest);
    font_draw(c, 18, 105, text, th->dim, 13);
    if (r->before > 0) {
        double change = (average(r) / r->before - 1) * 100;
        if (change > -0.5 && change < 0.5) snprintf(text, sizeof(text), "The same as the last time");
        else snprintf(text, sizeof(text), "%.0f%% %s than the last time", change < 0 ? -change : change, change < 0 ? "slower" : "faster");
        font_draw(c, 18, 124, text, th->dim, 13);
    }
    snprintf(text, sizeof(text), "%s, %s, %s", quality_names[r->quality], size_names[r->size], r->threads ? "1 processor" : "all processors");
    font_draw(c, 18, 147, text, th->dim, 13);
    /* Each part of the flight. */
    double most = 0;
    for (int i = 0; i < SCENE_PARTS; i++) {
        double fps = r->part_seconds[i] > 0 ? r->part_pictures[i] / r->part_seconds[i] : 0;
        if (fps > most) most = fps;
    }
    for (int i = 0; i < SCENE_PARTS; i++) {
        double fps = r->part_seconds[i] > 0 ? r->part_pictures[i] / r->part_seconds[i] : 0;
        int y = 16 + 25 * i, x = 420, room = c->width - x - 64, wide = most > 0 ? (int)(room * fps / most) : 0;
        font_draw(c, 270, y, scene_part_name(i), th->ink, 13);
        canvas_round(c, x, y + 3, room, 10, 5, th->pressed, 255);
        if (wide >= 10) canvas_round(c, x, y + 3, wide, 10, 5, th->accent, 255);
        snprintf(text, sizeof(text), "%.1f", fps);
        font_draw(c, x + room + 10, y, text, th->dim, 13);
    }
}

static void copy_result(void) {
    char text[900];
    const struct result *r = &result;
    int n = snprintf(text, sizeof(text), "Skylands 1.0: score %d\n%.1f frames a second, %.1f in the slowest 1%%\n%s, %s, %s\n%s, %d processors\n",
                     score(r), average(r), r->slowest, quality_names[r->quality], size_names[r->size],
                     r->threads ? "1 processor used" : "all processors used", machine.processor, machine.cpus);
    for (int i = 0; i < SCENE_PARTS && n > 0 && n < (int)sizeof(text); i++) {
        n += snprintf(text + n, sizeof(text) - (size_t)n, "%s: %.1f\n", scene_part_name(i),
                      r->part_seconds[i] > 0 ? r->part_pictures[i] / r->part_seconds[i] : 0);
    }
    clipboard_copy(ui.window, text, strlen(text));
}

/* What was chosen the last time. */
static void choice_load(struct ui_widget *w, const char *name, int otherwise) {
    char text[8];
    int chosen = app_setting_get(name, text, sizeof(text)) ? atoi(text) : otherwise;
    ui_choose(w, chosen >= 0 && chosen < w->count ? chosen : otherwise);
}
static void choice_save(const struct ui_widget *w, const char *name) {
    char text[8];
    snprintf(text, sizeof(text), "%d", w->selected);
    app_setting_set(name, text);
}

static bool open_window(void) {
    if (ui_open(&ui, "Skylands", W, H, 0) < 0) return false;
    struct ui_widget *all[] = { &start, &view, &quality_label, &quality, &size_label, &size, &threads_label, &threads, &copy, &outcome };
    for (int i = 0; i < COUNT(all); i++) ui_add(&ui, all[i]);
    copy.disabled = !result.there;
    ui_place(&view, 0, 0, W, HERO_H);
    for (int i = 0; i < 3; i++) {
        struct ui_widget *label = i == 0 ? &quality_label : i == 1 ? &size_label : &threads_label;
        struct ui_widget *choice = i == 0 ? &quality : i == 1 ? &size : &threads;
        ui_place(label, PAD + 144 * i, ROW_Y, 132, 18);
        ui_place(choice, PAD + 144 * i, ROW_Y + 22, 132, 30);
    }
    ui_place(&copy, W - PAD - 220, ROW_Y + 22, 88, 30);
    ui_place(&start, W - PAD - 120, ROW_Y + 22, 120, 30);
    ui_place(&outcome, PAD, RESULT_Y, W - 2 * PAD, RESULT_H);
    ui_draw(&ui);
    ui_focus(&ui, &start);
    return true;
}

/* ---- Without a window ------------------------------------------------------------------------- */

static int fail(const char *why) {
    fprintf(stderr, "skylands: %s\n", why);
    return 1;
}

static int measure(int argc, char **argv) {
    int how = 1, width = 640, height = 360, workers = machine.cpus, pictures = 0;
    struct flight f;
    struct render_counts counts;
    if (argc > 2) {
        for (how = 0; how < COUNT(quality_names) && strcasecmp(argv[2], quality_names[how]) != 0; how++) { }
        if (how == COUNT(quality_names)) return fail("the quality is low, medium or high");
    }
    if (argc > 3 && (sscanf(argv[3], "%dx%d", &width, &height) != 2 || width < 64 || height < 64 || width > 3840 || height > 2160)) {
        return fail("the size is as 640x360, up to 3840x2160");
    }
    if (argc > 4 && ((workers = atoi(argv[4])) < 1 || workers > MOST_THREADS)) return fail("from 1 to 16 threads");
    if (!flight_begin(&f, how, width, height, workers)) return fail("not enough memory");
    bool ok = flight_draw(&f, 0, &counts);
    double all = 0;
    for (int part = 0; ok && part < SCENE_PARTS; part++) {
        double from = now();
        for (int i = 0; ok && i < 5; i++, pictures++) ok = flight_draw(&f, ((float)part + ((float)i + 0.5f) / 5) * SCENE_PART_SECONDS, &counts);
        double took = now() - from;
        all += took;
        printf("%-20s %7.1f ms a frame\n", scene_part_name(part), took * 1000 / 5);
    }
    if (ok) {
        printf("%s, %d x %d, %d thread%s: %.1f frames a second\n", quality_names[how], width, height, pool_threads(f.pool),
               pool_threads(f.pool) == 1 ? "" : "s", pictures / all);
    }
    flight_end(&f);
    return ok ? 0 : fail("not enough memory");
}

/* The pictures of a few moments, one after the other. NULL: not enough memory. */
static uint32_t *check_pictures(int how, int workers, size_t size) {
    struct flight f;
    struct render_counts counts;
    uint32_t *all = malloc(3 * size);
    if (all == NULL || !flight_begin(&f, how, 200, 120, workers)) {
        free(all);
        return NULL;
    }
    bool ok = true;
    for (int i = 0; ok && i < 3; i++) {
        ok = flight_draw(&f, ((float)(2 * i) + 0.5f) * SCENE_PART_SECONDS, &counts) && counts.drawn > 100;
        memcpy((uint8_t *)all + (size_t)i * size, f.picture, size);
    }
    flight_end(&f);
    if (ok) return all;
    free(all);
    return NULL;
}

static int check(void) {
    const size_t size = 200 * 120 * sizeof(uint32_t);
    for (int how = 0; how < COUNT(qualities); how++) {
        uint32_t *one = check_pictures(how, 1, size), *four = check_pictures(how, 4, size);
        bool drawn = one && four, same = drawn && memcmp(one, four, 3 * size) == 0;
        free(one);
        free(four);
        if (!drawn) return fail("not enough memory");
        if (!same) return fail("one thread and four draw different pictures");
    }
    printf("skylands: one thread and four draw the same\n");
    return 0;
}

int main(int argc, char **argv) {
    machine_describe(&machine);
    if (machine.cpus < 1) machine.cpus = 1;
    if (argc > 1 && strcmp(argv[1], "measure") == 0) return measure(argc, argv);
    if (argc > 1 && strcmp(argv[1], "check") == 0) return check();
    if (argc > 1) return fail("usage: skylands [check | measure [QUALITY [WIDTHxHEIGHT [THREADS]]]]");
    choice_load(&quality, "quality", 1);
    choice_load(&size, "size", 0);
    choice_load(&threads, "threads", 0);
    if (!open_window()) return fail("no desktop");
    make_hero();
    ui_redraw(&ui, &view);
    for (;;) {
        struct ui_action a = ui_wait(&ui, 60000);
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_SELECTED && a.widget == &quality) choice_save(&quality, "quality");
        if (a.kind == UI_SELECTED && a.widget == &size) choice_save(&size, "size");
        if (a.kind == UI_SELECTED && a.widget == &threads) choice_save(&threads, "threads");
        if (a.kind == UI_CLICKED && a.widget == &copy) copy_result();
        if (a.kind == UI_CLICKED && a.widget == &start) {
            ui_close(&ui);
            run();
            if (!open_window()) return fail("the desktop is gone");
        }
    }
    ui_close(&ui);
    free(hero.pixels);
    return 0;
}
