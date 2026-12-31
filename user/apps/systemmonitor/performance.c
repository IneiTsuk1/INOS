/* System Monitor's page Performance: a card for the processors, the memory, each disk
   and the network, and a large graph with the facts of the chosen one. See monitor.h. */
#include "monitor.h"
#include "canvas.h"
#include "font.h"
#include "netinfo.h"
#include "storage.h"
#include "theme.h"

#define SAMPLES    120                      /* two minutes */
#define MOST_CARDS (MOST_DISKS + 3)
#define SMALL_W    52                       /* the graph on a card */
#define GREEN      RGB(70, 170, 130)
#define AMBER      RGB(214, 140, 60)
#define VIOLET     RGB(136, 118, 217)

/* What is measured, the newest last. */
struct past { float value[SAMPLES]; int count; };

static struct past cpu_past, memory_past, each_past[MOST_PROCESSORS], net_in, net_out;
static struct disk_past { char name[16]; struct past in, out; } disk_past[MOST_DISKS];

enum card_kind { CARD_CPU, CARD_MEMORY, CARD_DISK, CARD_NET };
struct card { enum card_kind kind; char name[16]; };      /* name: a disk's */
static struct card chosen = { CARD_CPU, "" };
static bool split;

static struct memory uses;
static struct network_state network;
static struct volume volumes[32];
static int volume_count;

/* ---- Remembering ------------------------------------------------------------------------- */

static void remember(struct past *p, double value) {
    memmove(p->value, p->value + 1, (SAMPLES - 1) * sizeof(p->value[0]));
    p->value[SAMPLES - 1] = value < 0 ? 0 : (float)value;
    if (p->count < SAMPLES) p->count++;
}

static struct disk_past *past_of(const char *name) {
    for (int i = 0; i < MOST_DISKS; i++) if (strcmp(disk_past[i].name, name) == 0) return &disk_past[i];
    return NULL;
}

static bool there(const char *disk) {
    for (int i = 0; i < machine.disk_count; i++) if (strcmp(machine.disks[i].name, disk) == 0) return true;
    return false;
}

void performance_remember(void) {
    remember(&cpu_past, machine.busy / 100);
    remember(&memory_past, machine.memory_kb ? 1 - (double)machine.free_kb / (double)machine.memory_kb : 0);
    for (int i = 0; i < machine.cpus && i < MOST_PROCESSORS; i++) remember(&each_past[i], machine.processors[i].busy / 100);
    remember(&net_in, machine.net.in_s);
    remember(&net_out, machine.net.out_s);
    for (int i = 0; i < MOST_DISKS; i++) if (disk_past[i].name[0] && !there(disk_past[i].name)) disk_past[i] = (struct disk_past){ 0 };
    for (int i = 0; i < machine.disk_count; i++) {
        const struct traffic *d = &machine.disks[i];
        struct disk_past *p = past_of(d->name);
        if (p == NULL && (p = past_of("")) != NULL) snprintf(p->name, sizeof(p->name), "%s", d->name);
        if (p == NULL) continue;
        remember(&p->in, d->in_s);
        remember(&p->out, d->out_s);
    }
}

void performance_look(void) {
    look_at_memory(&uses);
    network_look(&network);
    volume_count = volumes_list(volumes, 32);
}

/* ---- The cards ----------------------------------------------------------------------------- */

static int cards(struct card *out) {
    int n = 0;
    out[n++] = (struct card){ CARD_CPU, "" };
    out[n++] = (struct card){ CARD_MEMORY, "" };
    for (int i = 0; i < machine.disk_count; i++) {
        out[n] = (struct card){ .kind = CARD_DISK };
        snprintf(out[n++].name, sizeof(out[0].name), "%s", machine.disks[i].name);
    }
    if (machine.has_net) out[n++] = (struct card){ CARD_NET, "" };
    return n;
}

static bool same(const struct card *a, const struct card *b) {
    return a->kind == b->kind && strcmp(a->name, b->name) == 0;
}

/* The place of the chosen card in the list. A disk that was pulled out makes place for the first. */
static int chosen_card(const struct card *all, int count) {
    for (int i = 0; i < count; i++) if (same(&all[i], &chosen)) return i;
    chosen = all[0];
    return 0;
}

int performance_list_height(void) {
    struct card all[MOST_CARDS];
    return cards(all) * PERFORMANCE_CARD_H;
}

int performance_chosen_top(void) {
    struct card all[MOST_CARDS];
    return chosen_card(all, cards(all)) * PERFORMANCE_CARD_H;
}

void performance_click(int y) {
    struct card all[MOST_CARDS];
    int count = cards(all), i = y / PERFORMANCE_CARD_H;
    if (y >= 0 && i < count) chosen = all[i];
}

bool performance_key(int key) {
    struct card all[MOST_CARDS];
    int count = cards(all), i = chosen_card(all, count);
    if (key == KEY_UP) i--;
    else if (key == KEY_DOWN) i++;
    else if (key == KEY_HOME) i = 0;
    else if (key == KEY_END) i = count - 1;
    else return false;
    if (i >= 0 && i < count) chosen = all[i];
    return true;
}

bool performance_can_split(void) { return chosen.kind == CARD_CPU && machine.cpus > 1; }
bool performance_is_split(void)  { return split; }
void performance_split(bool each) { split = each; }

static const struct volume *volume_of(const char *name) {
    for (int i = 0; i < volume_count; i++) if (strcmp(volumes[i].name, name) == 0) return &volumes[i];
    return NULL;
}

static const struct traffic *traffic_of(const char *name) {
    static const struct traffic none;
    for (int i = 0; i < machine.disk_count; i++) if (strcmp(machine.disks[i].name, name) == 0) return &machine.disks[i];
    return &none;
}

static void disk_title(const char *name, char *out, size_t size) {
    char kind[24] = "Disk";
    struct volume v = { 0 };
    snprintf(v.name, sizeof(v.name), "%s", name);
    volume_title(&v, kind, sizeof(kind));
    snprintf(out, size, "%s (%s)", kind, name);
}

static void rate_words(char *out, size_t size, double bytes) {
    char words[24];
    size_words(words, sizeof(words), (unsigned long)(bytes / 1024 + 0.5));
    snprintf(out, size, "%s/s", words);
}

/* ---- Graphs --------------------------------------------------------------------------------- */

static float largest(const struct past *a, const struct past *b) {
    float most = 0;
    for (int i = 0; i < SAMPLES; i++) {
        if (a->value[i] > most) most = a->value[i];
        if (b && b->value[i] > most) most = b->value[i];
    }
    return most;
}

/* The top of a graph of bytes a second: 100 KB, 500 KB, 1 MB, 5 MB ... */
static float round_top(float most) {
    float top = 100 * 1024;
    for (bool five = false; top < most && top < 1e12f; five = !five) top *= five ? 2 : 5;
    return top;
}

/* `p` as a line, with the part below it tinted; or `dashed` and without that. */
static void draw_past(struct canvas *c, const struct past *p, float top, uint32_t colour, bool dashed) {
    int before = -1, w = c->width, h = c->height;
    for (int x = 0; x < w && w > 1; x++) {
        float at = (float)(SAMPLES - 1) * (float)x / (float)(w - 1);
        int i = (int)at, after = i + 1 < SAMPLES ? i + 1 : i;
        if (i < SAMPLES - p->count) continue;
        float value = (p->value[i] + (p->value[after] - p->value[i]) * (at - (float)i)) / top;
        if (value > 1) value = 1;
        int y = h - 1 - (int)(value * (float)(h - 2));
        int from = before < 0 || before > y ? y : before, to = before > y ? before : y;
        if (!dashed) canvas_fill_alpha(c, x, y, 1, h - y, colour, 48);
        if (!dashed || x / 4 % 2 == 0) canvas_fill(c, x, from, 1, to - from + 1, colour);
        before = y;
    }
}

struct graph { const struct past *first, *second; float top; uint32_t colour; };

static void draw_graph(struct canvas *c, int x, int y, int w, int h, const struct graph *g, bool grid) {
    if (w < 12 || h < 12) return;
    canvas_fill(c, x, y, w, h, theme()->field);
    for (int i = 1; i < 10 && grid; i++) {
        canvas_fill_alpha(c, x, y + h * i / 10, w, 1, g->colour, 40);
        canvas_fill_alpha(c, x + w * i / 10, y, 1, h, g->colour, 40);
    }
    struct canvas in = canvas_part(c, x + 1, y + 1, w - 2, h - 2);
    draw_past(&in, g->first, g->top, g->colour, false);
    if (g->second) draw_past(&in, g->second, g->top, g->colour, true);
    canvas_fill_alpha(c, x, y, w, 1, g->colour, 200);
    canvas_fill_alpha(c, x, y + h - 1, w, 1, g->colour, 200);
    canvas_fill_alpha(c, x, y, 1, h, g->colour, 200);
    canvas_fill_alpha(c, x + w - 1, y, 1, h, g->colour, 200);
}

static struct graph graph_of(const struct card *k) {
    static const struct past none;
    if (k->kind == CARD_CPU) return (struct graph){ &cpu_past, NULL, 1, theme()->accent };
    if (k->kind == CARD_MEMORY) return (struct graph){ &memory_past, NULL, 1, VIOLET };
    const struct disk_past *d = k->kind == CARD_DISK ? past_of(k->name) : NULL;
    struct graph g = { k->kind == CARD_NET ? &net_in : d ? &d->in : &none, k->kind == CARD_NET ? &net_out : d ? &d->out : &none,
                       1, k->kind == CARD_NET ? AMBER : GREEN };
    g.top = round_top(largest(g.first, g.second));
    return g;
}

static double used_share(void) {
    return machine.memory_kb ? 100 * (1 - (double)machine.free_kb / (double)machine.memory_kb) : 0;
}

void performance_draw_list(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    struct card all[MOST_CARDS];
    int count = cards(all), now = chosen_card(all, count), size = th->text_size, wide = c->width - (w->max > w->h ? 12 : 4);
    canvas_fill(c, 0, 0, c->width, c->height, th->card);
    for (int i = 0; i < count; i++) {
        int y = i * PERFORMANCE_CARD_H - w->top, x = 14 + SMALL_W + 10;
        char title[40] = "CPU", first[48] = "", second[48] = "", a[24], b[24];
        struct graph g = graph_of(&all[i]);
        if (y + PERFORMANCE_CARD_H <= 0 || y >= c->height) continue;
        if (i == now) {
            canvas_round(c, 0, y + 2, wide, PERFORMANCE_CARD_H - 4, 6, th->pressed, 150);
            canvas_round(c, 1, y + 18, 3, PERFORMANCE_CARD_H - 36, 2, th->accent, 255);
        }
        draw_graph(c, 12, y + 12, SMALL_W, PERFORMANCE_CARD_H - 24, &g, false);
        if (all[i].kind == CARD_CPU) {
            snprintf(first, sizeof(first), "%.0f%%", machine.busy);
            if (machine.mhz) snprintf(first, sizeof(first), "%.0f%%  %.2f GHz", machine.busy, machine.mhz / 1000.0);
        } else if (all[i].kind == CARD_MEMORY) {
            snprintf(title, sizeof(title), "Memory");
            size_words(a, sizeof(a), machine.memory_kb - machine.free_kb);
            size_words(b, sizeof(b), machine.memory_kb);
            snprintf(first, sizeof(first), "%s of %s", a, b);
            snprintf(second, sizeof(second), "%.0f%%", used_share());
        } else {
            const struct traffic *t = all[i].kind == CARD_NET ? &machine.net : traffic_of(all[i].name);
            if (all[i].kind == CARD_NET) snprintf(title, sizeof(title), "Ethernet");
            else disk_title(all[i].name, title, sizeof(title));
            rate_words(a, sizeof(a), t->in_s);
            rate_words(b, sizeof(b), t->out_s);
            snprintf(first, sizeof(first), all[i].kind == CARD_NET ? "Down %s" : "Read %s", a);
            snprintf(second, sizeof(second), all[i].kind == CARD_NET ? "Up %s" : "Write %s", b);
        }
        int top = y + (second[0] ? 7 : 14);
        font_draw_in(c, x, top, wide - x - 4, title, th->ink, size);
        font_draw_in(c, x, top + 17, wide - x - 4, first, th->dim, size - 1);
        font_draw_in(c, x, top + 32, wide - x - 4, second, th->dim, size - 1);
    }
}

/* ---- The chosen one, in large ----------------------------------------------------------------- */

static void draw_right(struct canvas *c, int y, const char *text, uint32_t colour, int size, int room) {
    int wide = font_width(text, size);
    if (wide > room) wide = room;
    font_draw_in(c, c->width - wide, y, room, text, colour, size);
}

/* A fact: what it is, and under that how much, in large. */
static void fact(struct canvas *c, int x, int y, const char *what, const char *much) {
    font_draw(c, x, y, what, theme()->dim, theme()->text_size - 1);
    font_draw(c, x, y + 15, much, theme()->ink, theme()->text_size + 5);
}

/* A smaller one, on one line; not in a window that has no room for it. */
static void detail(struct canvas *c, int x, int y, const char *what, const char *is) {
    int size = theme()->text_size - 1;
    if (c->width - x - 92 < 50) return;
    font_draw(c, x, y, what, theme()->dim, size);
    font_draw_in(c, x + 92, y, c->width - x - 92, is, theme()->ink, size);
}

#define FACTS_H 104                         /* two lines of facts */
#define FACT_W  100

static void draw_each(struct canvas *c, int y, int h) {
    int count = machine.cpus < MOST_PROCESSORS ? machine.cpus : MOST_PROCESSORS, across = count <= 4 ? 2 : 4;
    int down = (count + across - 1) / across, w = (c->width - 8 * (across - 1)) / across, high = (h - 8 * (down - 1)) / down;
    for (int i = 0; i < count; i++) {
        const struct processor *p = &machine.processors[i];
        struct graph g = { &each_past[i], NULL, 1, theme()->accent };
        char words[64];
        int x = i % across * (w + 8), top = y + i / across * (high + 8);
        draw_graph(c, x, top, w, high, &g, true);
        snprintf(words, sizeof(words), "CPU %d   %.0f%%", i, p->busy);
        if (high >= 26) font_draw_in(c, x + 7, top + 5, w - 14, words, theme()->ink, theme()->text_size - 1);
        snprintf(words, sizeof(words), "%d waiting, %.0f switches/s", p->waiting, p->switches_s);
        if (high >= 46) font_draw_in(c, x + 7, top + 21, w - 14, words, theme()->dim, theme()->text_size - 2);
    }
}

static void cpu_facts(struct canvas *c, int y) {
    char words[48];
    int programs = 0, threads = 0, waiting = 0, right = 3 * FACT_W + 10;
    double switches = 0;
    unsigned long up = (unsigned long)machine.up_s;
    for (int i = 0; i < machine.task_count; i++) {
        programs += !machine.tasks[i].kernel;
        threads += machine.tasks[i].threads;
    }
    for (int i = 0; i < machine.cpus && i < MOST_PROCESSORS; i++) {
        waiting += machine.processors[i].waiting;
        switches += machine.processors[i].switches_s;
    }
    snprintf(words, sizeof(words), "%.0f%%", machine.busy);
    fact(c, 0, y, "Utilisation", words);
    if (machine.mhz) snprintf(words, sizeof(words), "%.2f GHz", machine.mhz / 1000.0);
    if (machine.mhz) fact(c, FACT_W, y, "Speed", words);
    snprintf(words, sizeof(words), "%lu:%02lu:%02lu:%02lu", up / 86400, up / 3600 % 24, up / 60 % 60, up % 60);
    fact(c, (machine.mhz ? 2 : 1) * FACT_W, y, "Up time", words);
    snprintf(words, sizeof(words), "%d", programs);
    fact(c, 0, y + 48, "Processes", words);
    snprintf(words, sizeof(words), "%d", threads);
    fact(c, FACT_W, y + 48, "Threads", words);
    snprintf(words, sizeof(words), "%d", waiting);
    fact(c, 2 * FACT_W, y + 48, "Waiting", words);
    snprintf(words, sizeof(words), "%d", machine.cpus);
    detail(c, right, y + 2, "Processors:", words);
    snprintf(words, sizeof(words), "%.0f/s", switches);
    detail(c, right, y + 20, "Switches:", words);
}

static void memory_facts(struct canvas *c, int y) {
    char words[48], other[24];
    int right = 3 * FACT_W + 10;
    draw_memory_use(c, 0, y, c->width, &uses);
    y += MEMORY_USE_H + 8;
    size_words(words, sizeof(words), machine.memory_kb - machine.free_kb);
    fact(c, 0, y, "In use", words);
    size_words(words, sizeof(words), machine.free_kb);
    fact(c, FACT_W, y, "Free", words);
    if (machine.swap_kb) size_words(words, sizeof(words), machine.swap_kb - machine.swap_free_kb);
    fact(c, 2 * FACT_W, y, "Swapped out", machine.swap_kb ? words : "None");
    snprintf(words, sizeof(words), "%d", uses.stacks);
    detail(c, right, y + 2, "Kernel stacks:", words);
    snprintf(other, sizeof(other), "%.1f/%lu KB", (double)uses.stack_deepest / 1024, uses.stack_size / 1024);
    detail(c, right, y + 20, "Deepest one:", other);
}

/* Where a disk or a part of it is mounted, and how full that is. */
static void disk_places(const char *name, char *where, size_t size, char *full, size_t full_size) {
    uint64_t used = 0, room = 0;
    where[0] = full[0] = '\0';
    for (int i = 0; i < volume_count; i++) {
        const struct volume *v = &volumes[i];
        if (!v->mounted || (strcmp(v->name, name) != 0 && strcmp(v->whole, name) != 0)) continue;
        size_t n = strlen(where);
        snprintf(where + n, size - n, "%s%s", n ? ", " : "", v->path);
        if (v->counted) used += v->used, room += v->room;
    }
    char words[24];
    size_words(words, sizeof(words), (unsigned long)(used / 1024));
    if (room) snprintf(full, full_size, "%s (%.0f%%)", words, 100 * (double)used / (double)room);
}

static void traffic_facts(struct canvas *c, int y, const struct card *k) {
    const struct traffic *t = k->kind == CARD_NET ? &machine.net : traffic_of(k->name);
    const struct volume *v = k->kind == CARD_DISK ? volume_of(k->name) : NULL;
    bool net = k->kind == CARD_NET;
    char words[64], full[48];
    int right = 2 * FACT_W + 58, wide = FACT_W + 20;
    rate_words(words, sizeof(words), t->in_s);
    fact(c, 0, y, net ? "Receive" : "Read speed", words);
    rate_words(words, sizeof(words), t->out_s);
    fact(c, wide, y, net ? "Send (dashed)" : "Write speed (dashed)", words);
    size_words(words, sizeof(words), (unsigned long)(t->in / 1024));
    fact(c, 0, y + 48, net ? "Received in all" : "Read in all", words);
    size_words(words, sizeof(words), (unsigned long)(t->out / 1024));
    fact(c, wide, y + 48, net ? "Sent in all" : "Written in all", words);
    if (net) {
        detail(c, right, y + 2, "Cable:", network.linked ? "Connected" : "Not connected");
        detail(c, right, y + 20, "IPv4 address:", network.address[0] ? network.address : "None");
        detail(c, right, y + 38, "Router:", network.router[0] ? network.router : "None");
        detail(c, right, y + 56, "DNS server:", network.dns[0] ? network.dns : "None");
        detail(c, right, y + 74, "Hardware:", network.mac);
    } else if (v) {
        size_words(words, sizeof(words), v->kb);
        detail(c, right, y + 2, "Capacity:", words);
        disk_places(k->name, words, sizeof(words), full, sizeof(full));
        detail(c, right, y + 20, "Mounted at:", words[0] ? words : "Nowhere");
        detail(c, right, y + 38, "In use:", full[0] ? full : "Not known");
        detail(c, right, y + 56, "Changes:", v->read_only ? "Read-only" : "Allowed");
        snprintf(words, sizeof(words), "%lu", v->failed);
        detail(c, right, y + 74, "Errors:", words);
    }
}

void performance_draw(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    static char processor[64];
    struct card all[MOST_CARDS];
    char title[40] = "CPU", about[64] = "", top[24] = "100%";
    const char *what = "Utilisation";
    int size = th->text_size, below = FACTS_H;
    (void)w;
    canvas_fill(c, 0, 0, c->width, c->height, th->card);
    chosen_card(all, cards(all));
    struct graph g = graph_of(&chosen);
    if (chosen.kind == CARD_CPU) {
        struct machine_info info;
        if (!processor[0]) {
            machine_describe(&info);
            snprintf(processor, sizeof(processor), "%s", info.processor);
        }
        snprintf(about, sizeof(about), "%s", processor);
        if (split && machine.cpus > 1) what = "Utilisation of each processor";
    } else if (chosen.kind == CARD_MEMORY) {
        snprintf(title, sizeof(title), "Memory");
        what = "Memory in use";
        size_words(about, sizeof(about), machine.memory_kb);
        snprintf(top, sizeof(top), "%s", about);
        below = MEMORY_USE_H + 8 + FACTS_H / 2;
    } else {
        const struct volume *v = volume_of(chosen.name);
        if (chosen.kind == CARD_NET) snprintf(title, sizeof(title), "Ethernet");
        else disk_title(chosen.name, title, sizeof(title));
        if (chosen.kind == CARD_DISK && v && strcmp(v->model, "-") != 0) snprintf(about, sizeof(about), "%s", v->model);
        what = chosen.kind == CARD_NET ? "Throughput" : "Disk transfer rate";
        rate_words(top, sizeof(top), g.top);
    }
    int wide = font_width(title, size + 8), y = 34, h = c->height - y - 18 - 24 - below;
    font_draw_in(c, 0, 0, c->width, title, th->ink, size + 8);
    draw_right(c, 8, about, th->dim, size, c->width - wide - 20);
    font_draw_in(c, 0, y, c->width - 90, what, th->dim, size - 1);
    draw_right(c, y, top, th->dim, size - 1, 90);
    y += 18;
    if (h < 48) h = 48;                     /* what is below then goes out of view */
    if (chosen.kind == CARD_CPU && split && machine.cpus > 1) draw_each(c, y, h);
    else draw_graph(c, 0, y, c->width, h, &g, true);
    y += h + 3;
    font_draw(c, 0, y, "2 minutes", th->dim, size - 1);
    draw_right(c, y, "0", th->dim, size - 1, 90);
    y += 21;
    if (chosen.kind == CARD_CPU) cpu_facts(c, y);
    else if (chosen.kind == CARD_MEMORY) memory_facts(c, y);
    else traffic_facts(c, y, &chosen);
}
