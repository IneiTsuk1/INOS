#include "render.h"
#include <stdlib.h>
#include <string.h>
#include "pool.h"
#include "shade.h"

#define TILE      64                    /* samples, each way: all of a tile stays in the processor's cache */
#define FINE      16                    /* corners are at sixteenths of a sample */
#define NEAREST   0.15f                 /* what is closer to the eye does not show */
#define GUARD     12000.0f              /* samples from the middle that a corner may be off the screen */
#define MOST_CUT  10                    /* corners of a triangle after five cuts, and to spare */
#define BLOCK     4096                  /* triangles are kept in blocks of so many, which never move, */
#define BLOCKS    1024                  /*   and a thread has at most so many blocks: a mark has three bytes */

/* A corner where it is on the screen: x and y from -w to w, and what is mixed between corners. */
enum { NORMAL = 0, COLOUR = 3, GLOW = 6, VALUES = 7 };
struct placed {
    float x, y, w, depth;               /* depth: larger is nearer. The camera's is 1 / w */
    float values[VALUES];
};

/* A triangle, ready to be drawn. For its edge i, a * x + b * y + c is positive inside. */
struct triangle {
    int64_t c[3];
    int32_t a[3], b[3];
    int16_t left, top, right, bottom;   /* the samples that it can touch, all included */
    float x, y;                         /* its first corner. From there, for each sample to the right and down: */
    float depth, depth_x, depth_y;
    float second_x, second_y;           /* how much of the second corner, */
    float third_x, third_y;             /*   and of the third, both times the depth */
};
struct look { float first[VALUES], second[VALUES], third[VALUES]; };    /* the last two less the first */

struct list { uint32_t *items; int count, room; };

/* What one thread has made. */
struct share {
    struct triangle *triangles[BLOCKS];
    struct look *looks[BLOCKS];         /* the camera's only */
    int count;
    struct list *tiles;                 /* for each tile, the numbers of those that touch it */
    int in_view;
};

/* A picture that triangles are drawn on: the camera's, or the shadows'. */
struct target {
    int width, height, across, down;    /* samples, tiles */
    bool camera;
    struct share shares[MOST_THREADS];
};

struct work_space {
    struct placed *corners;             /* a mesh's */
    int room;
    float depth[TILE * TILE] __attribute__((aligned(16)));
    uint32_t marks[TILE * TILE] __attribute__((aligned(16)));       /* thread << 24 | number + 1; 0: nothing */
    float red[TILE * TILE] __attribute__((aligned(16)));
    float green[TILE * TILE] __attribute__((aligned(16)));
    float blue[TILE * TILE] __attribute__((aligned(16)));
};

struct renderer {
    int width, height;
    struct quality quality;
    struct pool *pool;
    struct target screen, shadows;
    float *shadow_depth;
    struct shadow_map shadow_map;
    struct work_space *spaces[MOST_THREADS];
    bool no_memory;
    /* This frame's. */
    const struct view *view;
    const struct draw *draws;
    struct target *target;
    int *order;                         /* the draws that may be in view, the nearest first */
    float *distances;
    int order_room, order_count;
    uint32_t *out;
    int pitch;
};

/* Room for one more. */
static bool grow(struct renderer *r, void **items, int count, int *room, size_t size) {
    if (count < *room) return true;
    int larger = *room ? *room * 2 : 64;
    void *moved = realloc(*items, (size_t)larger * size);
    if (moved == NULL) {
        __atomic_store_n(&r->no_memory, true, __ATOMIC_RELAXED);
        return false;
    }
    *items = moved;
    *room = larger;
    return true;
}

/* ---- Triangles ---------------------------------------------------------------------- */

static int least(int a, int b) { return a < b ? a : b; }
static int most(int a, int b) { return a > b ? a : b; }

/* One that is wholly in front of the eye, and not too far off the screen. */
static void set_up(struct renderer *r, struct share *s, const struct placed *p0, const struct placed *p1, const struct placed *p2) {
    struct target *t = r->target;
    const struct placed *p[3] = { p0, p1, p2 };
    int32_t x[3], y[3];
    for (int i = 0; i < 3; i++) {
        float over = 1 / p[i]->w;
        x[i] = (int32_t)((p[i]->x * over + 1) * 0.5f * (float)(t->width * FINE) + 0.5f + GUARD * FINE) - (int32_t)(GUARD * FINE);
        y[i] = (int32_t)((1 - p[i]->y * over) * 0.5f * (float)(t->height * FINE) + 0.5f + GUARD * FINE) - (int32_t)(GUARD * FINE);
    }
    /* On the screen y goes down, so what was anticlockwise is clockwise if the corners go 0, 2, 1. */
    int64_t area = (int64_t)(x[2] - x[0]) * (y[1] - y[0]) - (int64_t)(y[2] - y[0]) * (x[1] - x[0]);
    if (area <= 0) return;                      /* its back, or its side */
    const struct placed *swap = p[1]; p[1] = p[2]; p[2] = swap;
    int32_t swap_x = x[1], swap_y = y[1];
    x[1] = x[2]; y[1] = y[2]; x[2] = swap_x; y[2] = swap_y;

    /* The samples whose middle can be inside. Shifting right rounds down, also below 0. */
    int left = most((least(x[0], least(x[1], x[2])) + FINE / 2 - 1) >> 4, 0);
    int top = most((least(y[0], least(y[1], y[2])) + FINE / 2 - 1) >> 4, 0);
    int right = least((most(x[0], most(x[1], x[2])) - FINE / 2) >> 4, t->width - 1);
    int bottom = least((most(y[0], most(y[1], y[2])) - FINE / 2) >> 4, t->height - 1);
    if (left > right || top > bottom) return;

    int block = s->count / BLOCK, place = s->count % BLOCK;
    if (block < BLOCKS && s->triangles[block] == NULL) s->triangles[block] = malloc(BLOCK * sizeof(struct triangle));
    if (block < BLOCKS && t->camera && s->looks[block] == NULL) s->looks[block] = malloc(BLOCK * sizeof(struct look));
    if (block >= BLOCKS || !s->triangles[block] || (t->camera && !s->looks[block])) {
        __atomic_store_n(&r->no_memory, true, __ATOMIC_RELAXED);
        return;
    }
    struct triangle *to = &s->triangles[block][place];
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3;
        int32_t dx = x[j] - x[i], dy = y[j] - y[i];
        /* A sample exactly on the edge between two triangles is the one's of which it is the left or top edge. */
        bool owns = dy < 0 || (dy == 0 && dx > 0);
        to->a[i] = -dy;
        to->b[i] = dx;
        to->c[i] = (int64_t)dy * x[i] - (int64_t)dx * y[i] - !owns;
    }
    to->left = (int16_t)left;
    to->top = (int16_t)top;
    to->right = (int16_t)right;
    to->bottom = (int16_t)bottom;
    float x1 = (float)(x[1] - x[0]) / FINE, y1 = (float)(y[1] - y[0]) / FINE;
    float x2 = (float)(x[2] - x[0]) / FINE, y2 = (float)(y[2] - y[0]) / FINE;
    float over = (float)(FINE * FINE) / (float)area;
    float d1 = p[1]->depth - p[0]->depth, d2 = p[2]->depth - p[0]->depth;
    to->x = (float)x[0] / FINE;
    to->y = (float)y[0] / FINE;
    to->depth = p[0]->depth;
    to->depth_x = (d1 * y2 - d2 * y1) * over;
    to->depth_y = (d2 * x1 - d1 * x2) * over;
    if (t->camera) {
        struct look *l = &s->looks[block][place];
        to->second_x = p[1]->depth * y2 * over;
        to->second_y = -p[1]->depth * x2 * over;
        to->third_x = -p[2]->depth * y1 * over;
        to->third_y = p[2]->depth * x1 * over;
        for (int i = 0; i < VALUES; i++) {
            l->first[i] = p[0]->values[i];
            l->second[i] = p[1]->values[i] - p[0]->values[i];
            l->third[i] = p[2]->values[i] - p[0]->values[i];
        }
    }
    for (int row = top / TILE; row <= bottom / TILE; row++) {
        for (int column = left / TILE; column <= right / TILE; column++) {
            struct list *tile = &s->tiles[row * t->across + column];
            if (grow(r, (void **)&tile->items, tile->count, &tile->room, sizeof(uint32_t))) {
                tile->items[tile->count++] = (uint32_t)s->count;
            }
        }
    }
    s->count++;
}

/* How far a corner is on the good side of a border: the nearest that shows, and the guard's four. */
static float beyond(const struct placed *p, int border, float wide, float high) {
    switch (border) {
    case 0:  return p->w - NEAREST;
    case 1:  return p->w * wide - p->x;
    case 2:  return p->w * wide + p->x;
    case 3:  return p->w * high - p->y;
    default: return p->w * high + p->y;
    }
}

/* Cut off what is outside those borders, and draw what is left. */
static void cut(struct renderer *r, struct share *s, const struct placed *corners[3], float wide, float high) {
    struct placed two[2][MOST_CUT];
    int count = 3, now = 0;
    for (int i = 0; i < 3; i++) two[0][i] = *corners[i];
    for (int border = 0; border < 5 && count >= 3; border++) {
        const struct placed *from = two[now];
        struct placed *to = two[1 - now];
        int kept = 0;
        for (int i = 0; i < count; i++) {
            const struct placed *a = &from[i], *b = &from[(i + 1) % count];
            float at_a = beyond(a, border, wide, high), at_b = beyond(b, border, wide, high);
            if (at_a >= 0 && kept < MOST_CUT) to[kept++] = *a;
            if ((at_a >= 0) == (at_b >= 0) || kept >= MOST_CUT) continue;
            float t = at_a / (at_a - at_b);
            struct placed *p = &to[kept++];
            p->x = mix(a->x, b->x, t);
            p->y = mix(a->y, b->y, t);
            p->w = mix(a->w, b->w, t);
            p->depth = r->target->camera ? 1 / p->w : mix(a->depth, b->depth, t);
            for (int v = 0; r->target->camera && v < VALUES; v++) p->values[v] = mix(a->values[v], b->values[v], t);
        }
        count = kept;
        now = 1 - now;
    }
    for (int i = 2; i < count; i++) set_up(r, s, &two[now][0], &two[now][i - 1], &two[now][i]);
}

static struct v3 turned(const struct draw *d, struct v3 a) {
    return add(scale(d->turn[0], a.x), add(scale(d->turn[1], a.y), scale(d->turn[2], a.z)));
}

/* One of the draws in view: every corner, and then every triangle. */
static void place_draw(void *context, int part, int thread) {
    struct renderer *r = context;
    const struct draw *d = &r->draws[r->order[part]];
    const struct mesh *m = d->mesh;
    const struct view *v = r->view;
    struct target *t = r->target;
    struct share *s = &t->shares[thread];
    struct work_space *space = r->spaces[thread];
    while (space->room < m->corner_count) {
        if (!grow(r, (void **)&space->corners, space->room, &space->room, sizeof(struct placed))) return;
    }
    struct v3 right, up, forward, from;
    if (t->camera) {
        right = scale(v->right, v->zoom * (float)t->height / (float)t->width);
        up = scale(v->up, v->zoom);
        forward = v->forward;
        from = v->eye;
    } else {
        right = scale(r->shadow_map.right, 1 / v->reach);
        up = scale(r->shadow_map.up, 1 / v->reach);
        forward = scale(v->light, 0.5f / v->reach);
        from = v->middle;
    }
    /* The mesh's own directions as they are on the screen: then each corner takes few steps. */
    struct v3 rows[3] = { right, up, forward }, moved = sub(d->at, from), by[3];
    float start[3];
    for (int i = 0; i < 3; i++) {
        by[i] = scale(V3(dot(rows[i], d->turn[0]), dot(rows[i], d->turn[1]), dot(rows[i], d->turn[2])), d->size);
        start[i] = dot(rows[i], moved);
    }
    for (int i = 0; i < m->corner_count; i++) {
        const struct corner *c = &m->corners[i];
        struct placed *p = &space->corners[i];
        p->x = dot(by[0], c->at) + start[0];
        p->y = dot(by[1], c->at) + start[1];
        float z = dot(by[2], c->at) + start[2];
        if (!t->camera) {
            p->w = 1;
            p->depth = z + 0.5f;
            continue;
        }
        struct v3 n = turned(d, c->normal);
        p->w = z;
        p->depth = z > NEAREST ? 1 / z : 0;     /* the others are cut */
        p->values[NORMAL] = n.x;
        p->values[NORMAL + 1] = n.y;
        p->values[NORMAL + 2] = n.z;
        p->values[COLOUR] = c->colour.x;
        p->values[COLOUR + 1] = c->colour.y;
        p->values[COLOUR + 2] = c->colour.z;
        p->values[GLOW] = c->glow;
    }
    float wide = 2 * GUARD / (float)t->width - 1, high = 2 * GUARD / (float)t->height - 1;
    for (int i = 0; i < m->triangle_count; i++) {
        const struct placed *p[3];
        bool whole = true;
        int outside = 31;                       /* the sides of the screen that all three are beyond */
        for (int j = 0; j < 3; j++) {
            const struct placed *c = p[j] = &space->corners[m->indices[3 * i + j]];
            outside &= (c->x < -c->w) | (c->x > c->w) << 1 | (c->y < -c->w) << 2 | (c->y > c->w) << 3 | (c->w < NEAREST) << 4;
            whole &= c->w >= NEAREST && c->x <= wide * c->w && c->x >= -wide * c->w && c->y <= high * c->w && c->y >= -high * c->w;
        }
        if (outside) continue;
        s->in_view++;
        if (whole) set_up(r, s, p[0], p[1], p[2]);
        else cut(r, s, p, wide, high);
    }
}

/* Which draws can be in view, the nearest first: what is behind them is then not worked out. */
static bool choose_draws(struct renderer *r, int count) {
    const struct view *v = r->view;
    if (count > r->order_room) {
        int *order = realloc(r->order, (size_t)count * sizeof(int));
        if (order) r->order = order;
        float *distances = realloc(r->distances, (size_t)count * sizeof(float));
        if (distances) r->distances = distances;
        if (!order || !distances) return false;
        r->order_room = count;
    }
    r->order_count = 0;
    float zoom_x = v->zoom * (float)r->screen.height / (float)r->screen.width;
    float side_x = 1 / sqrtf(1 + zoom_x * zoom_x), side_y = 1 / sqrtf(1 + v->zoom * v->zoom);
    for (int i = 0; i < count; i++) {
        const struct draw *d = &r->draws[i];
        float radius = d->mesh->radius * d->size, distance = 0;
        struct v3 middle = add(scale(turned(d, d->mesh->middle), d->size), d->at);
        if (r->target->camera) {
            struct v3 to = sub(middle, v->eye);
            float z = dot(to, v->forward), x = dot(to, v->right), y = dot(to, v->up);
            if (x < 0) x = -x;
            if (y < 0) y = -y;
            if (z < -radius || (x * zoom_x - z) * side_x > radius || (y * v->zoom - z) * side_y > radius) continue;
            distance = z - radius;
        }
        r->order[r->order_count] = i;
        r->distances[r->order_count++] = distance;
    }
    if (!r->target->camera) return true;
    for (int gap = r->order_count / 2; gap > 0; gap /= 2) {         /* Shell's way of sorting */
        for (int i = gap; i < r->order_count; i++) {
            int item = r->order[i], j = i;
            float distance = r->distances[i];
            for (; j >= gap && r->distances[j - gap] > distance; j -= gap) {
                r->order[j] = r->order[j - gap];
                r->distances[j] = r->distances[j - gap];
            }
            r->order[j] = item;
            r->distances[j] = distance;
        }
    }
    return true;
}

static bool place_all(struct renderer *r, struct target *t, int count) {
    struct target *before = r->target;
    r->target = t;
    for (int i = 0; i < pool_threads(r->pool); i++) {
        struct share *s = &t->shares[i];
        if (before && before != t) {            /* whose triangles are drawn: one memory does for both */
            struct share *old = &before->shares[i];
            memcpy(s->triangles, old->triangles, sizeof(s->triangles));
            memset(old->triangles, 0, sizeof(old->triangles));
        }
        s->count = s->in_view = 0;
        for (int j = 0; j < t->across * t->down; j++) s->tiles[j].count = 0;
    }
    if (!choose_draws(r, count)) return false;
    pool_run(r->pool, r->order_count, place_draw, r);
    return true;
}

/* ---- Tiles ----------------------------------------------------------------------------- */

/* Which of its samples are inside, and nearer than what is there. */
static void draw_triangle(struct work_space *space, const struct triangle *t, uint32_t mark, int tile_x, int tile_y) {
    int32_t a[3], b[3], c[3];
    for (int i = 0; i < 3; i++) {
        int64_t at = t->c[i] + (int64_t)t->a[i] * (tile_x * FINE + FINE / 2) + (int64_t)t->b[i] * (tile_y * FINE + FINE / 2);
        int64_t across = (int64_t)t->a[i] * FINE * (TILE - 1), down = (int64_t)t->b[i] * FINE * (TILE - 1);
        if (at + (across > 0 ? across : 0) + (down > 0 ? down : 0) < 0) return;             /* all outside */
        bool within = at + (across < 0 ? across : 0) + (down < 0 ? down : 0) >= 0;          /* all inside */
        a[i] = within ? 0 : t->a[i] * FINE;
        b[i] = within ? 0 : t->b[i] * FINE;
        c[i] = within ? 0 : (int32_t)at;        /* it fits: 0 is within the tile, and that is not large */
    }
    int left = most(t->left - tile_x, 0) & ~3, right = least(t->right - tile_x, TILE - 1);
    int top = most(t->top - tile_y, 0), bottom = least(t->bottom - tile_y, TILE - 1);
    const f4 quarter = { 0, 1, 2, 3 };
    i4 step[3], edge[3];
    for (int i = 0; i < 3; i++) step[i] = all_i(a[i] * 4);
    f4 depth_step = all(t->depth_x * 4);
    for (int y = top; y <= bottom; y++) {
        for (int i = 0; i < 3; i++) {
            i4 along = { 0, a[i], 2 * a[i], 3 * a[i] };
            edge[i] = all_i(c[i] + b[i] * y + a[i] * left) + along;
        }
        f4 depth = all(t->depth + t->depth_x * ((float)(tile_x + left) + 0.5f - t->x) + t->depth_y * ((float)(tile_y + y) + 0.5f - t->y)) +
                   quarter * all(t->depth_x);
        float *depths = &space->depth[y * TILE];
        uint32_t *marks = &space->marks[y * TILE];
        for (int x = left; x <= right; x += 4) {
            i4 outside = (edge[0] | edge[1] | edge[2]) >> 31;
            if (bits4(outside) != 15) {
                f4 there = (f4)_mm_load_ps(depths + x);
                i4 wins = ~outside & (i4)(depth > there);
                if (bits4(wins)) {
                    _mm_store_ps(depths + x, (__m128)choose4(wins, depth, there));
                    __m128i *at = (__m128i *)(marks + x);
                    _mm_store_si128(at, (__m128i)((wins & all_i((int32_t)mark)) | (~wins & (i4)_mm_load_si128(at))));
                }
            }
            for (int i = 0; i < 3; i++) edge[i] += step[i];
            depth += depth_step;
        }
    }
}

static void draw_tile(struct renderer *r, const struct target *t, struct work_space *space, int column, int row) {
    memset(space->depth, 0, sizeof(space->depth));
    if (t->camera) memset(space->marks, 0, sizeof(space->marks));
    for (int i = 0; i < pool_threads(r->pool); i++) {
        const struct share *s = &t->shares[i];
        const struct list *list = &s->tiles[row * t->across + column];
        for (int j = 0; j < list->count; j++) {
            uint32_t number = list->items[j];
            draw_triangle(space, &s->triangles[number / BLOCK][number % BLOCK], (uint32_t)i << 24 | (number + 1), column * TILE, row * TILE);
        }
    }
}

static void shadow_tile(void *context, int part, int thread) {
    struct renderer *r = context;
    struct target *t = &r->shadows;
    struct work_space *space = r->spaces[thread];
    int column = part % t->across, row = part / t->across;
    draw_tile(r, t, space, column, row);
    for (int y = 0; y < TILE; y++) {
        memcpy(&r->shadow_depth[(row * TILE + y) * t->width + column * TILE], &space->depth[y * TILE], TILE * sizeof(float));
    }
}

/* The light on the samples of a tile. */
static void light_tile(struct renderer *r, struct work_space *space, int tile_x, int tile_y, int wide, int high) {
    const struct view *v = r->view;
    const struct target *t = &r->screen;
    float over_x = (float)t->width / ((float)t->height * v->zoom), over_y = 1 / v->zoom;
    struct f43 right = all3(scale(v->right, over_x)), eye = all3(v->eye);
    const struct shadow_map *shadows = r->quality.shadows ? &r->shadow_map : NULL;
    for (int y = 0; y < high; y++) {
        float up = 1 - ((float)(tile_y + y) + 0.5f) * 2 / (float)t->height;
        struct f43 middle = all3(add(v->forward, scale(v->up, up * over_y)));
        for (int x = 0; x < wide; x += 4) {
            int at = y * TILE + x;
            f4 column = all((float)(tile_x + x) + 0.5f) + (f4){ 0, 1, 2, 3 };
            struct f43 ray = add43(middle, scale43(right, column * all(2 / (float)t->width) - all(1)));
            f4 long_ray = root4(dot43(ray, ray));
            struct f43 look = scale43(ray, all(1) / long_ray), light = { all(0), all(0), all(0) };
            const uint32_t *marks = &space->marks[at];
            i4 something = ~(i4)((i4)_mm_load_si128((const __m128i *)marks) == all_i(0));
            int left = bits4(something);
            if (left != 15) light = shade_nothing(v, &r->quality, look);
            if (left) {
                struct f43 normal = { all(0), all(0), all(1) }, colour = { all(0), all(0), all(0) };
                f4 glow = all(0);
                while (left) {                  /* most often all four are the same triangle's */
                    uint32_t mark = marks[__builtin_ctz((unsigned)left)];
                    i4 its = (i4)((i4)_mm_load_si128((const __m128i *)marks) == all_i((int32_t)mark));
                    left &= ~bits4(its);
                    const struct share *s = &t->shares[mark >> 24];
                    uint32_t number = (mark & 0xFFFFFF) - 1;
                    const struct triangle *tri = &s->triangles[number / BLOCK][number % BLOCK];
                    const struct look *l = &s->looks[number / BLOCK][number % BLOCK];
                    f4 dx = column - all(tri->x), dy = all((float)(tile_y + y) + 0.5f - tri->y);
                    f4 distance = all(1) / (all(tri->depth) + dx * all(tri->depth_x) + dy * all(tri->depth_y));
                    f4 second = (dx * all(tri->second_x) + dy * all(tri->second_y)) * distance;
                    f4 third = (dx * all(tri->third_x) + dy * all(tri->third_y)) * distance;
#define VALUE(i) (all(l->first[i]) + second * all(l->second[i]) + third * all(l->third[i]))
                    normal = choose43(its, (struct f43){ VALUE(NORMAL), VALUE(NORMAL + 1), VALUE(NORMAL + 2) }, normal);
                    colour = choose43(its, (struct f43){ VALUE(COLOUR), VALUE(COLOUR + 1), VALUE(COLOUR + 2) }, colour);
                    glow = choose4(its, VALUE(GLOW), glow);
#undef VALUE
                }
                /* Where there is nothing: some distance, which is not used. */
                f4 distance = all(1) / choose4(something, (f4)_mm_load_ps(&space->depth[at]), all(1));
                struct f43 place = add43(eye, scale43(ray, distance));
                light = choose43(something, shade_surface(v, &r->quality, shadows, place, normal, colour, glow, look, distance * long_ray), light);
            }
            light = shade_expose(light);
            _mm_store_ps(&space->red[at], (__m128)light.x);
            _mm_store_ps(&space->green[at], (__m128)light.y);
            _mm_store_ps(&space->blue[at], (__m128)light.z);
        }
    }
}

static void screen_tile(void *context, int part, int thread) {
    struct renderer *r = context;
    struct target *t = &r->screen;
    struct work_space *space = r->spaces[thread];
    int column = part % t->across, row = part / t->across, samples = r->quality.samples;
    int tile_x = column * TILE, tile_y = row * TILE;
    int wide = least(TILE, t->width - tile_x), high = least(TILE, t->height - tile_y);
    draw_tile(r, t, space, column, row);
    light_tile(r, space, tile_x, tile_y, wide, high);
    float share = 1 / (float)(samples * samples);
    for (int y = 0; y < high / samples; y++) {
        uint32_t *out = &r->out[(tile_y / samples + y) * r->pitch + tile_x / samples];
        for (int x = 0; x < wide / samples; x++) {
            float red = 0, green = 0, blue = 0;
            for (int j = 0; j < samples; j++) {
                for (int i = 0; i < samples; i++) {
                    int at = (y * samples + j) * TILE + x * samples + i;
                    red += space->red[at];
                    green += space->green[at];
                    blue += space->blue[at];
                }
            }
            out[x] = (uint32_t)(red * share) << 16 | (uint32_t)(green * share) << 8 | (uint32_t)(blue * share);
        }
    }
}

/* ---- For the program ---------------------------------------------------------------------- */

static bool make_target(struct target *t, int width, int height, bool camera, int threads) {
    t->width = width;
    t->height = height;
    t->across = (width + TILE - 1) / TILE;
    t->down = (height + TILE - 1) / TILE;
    t->camera = camera;
    for (int i = 0; i < threads; i++) {
        t->shares[i].tiles = calloc((size_t)t->across * (size_t)t->down, sizeof(struct list));
        if (t->shares[i].tiles == NULL) return false;
    }
    return true;
}

static void free_target(struct target *t) {
    for (int i = 0; i < MOST_THREADS; i++) {
        struct share *s = &t->shares[i];
        for (int j = 0; s->tiles && j < t->across * t->down; j++) free(s->tiles[j].items);
        free(s->tiles);
        for (int j = 0; j < BLOCKS; j++) {
            free(s->triangles[j]);
            free(s->looks[j]);
        }
    }
}

struct renderer *render_new(int width, int height, const struct quality *q, struct pool *pool) {
    struct renderer *r = calloc(1, sizeof(*r));
    if (r == NULL) return NULL;
    r->width = width;
    r->height = height;
    r->quality = *q;
    r->quality.shadows = q->shadows / TILE * TILE;      /* whole tiles */
    r->pool = pool;
    int threads = pool_threads(pool);
    bool ok = make_target(&r->screen, width * q->samples, height * q->samples, true, threads);
    if (ok && r->quality.shadows) {
        int size = r->quality.shadows;
        ok = make_target(&r->shadows, size, size, false, threads);
        r->shadow_depth = malloc((size_t)size * (size_t)size * sizeof(float));
        r->shadow_map.near = r->shadow_depth;
        r->shadow_map.size = size;
        ok = ok && r->shadow_depth;
    }
    for (int i = 0; ok && i < threads; i++) {
        r->spaces[i] = malloc(sizeof(struct work_space));        /* malloc's are at multiples of 16 */
        ok = r->spaces[i] != NULL;
        if (ok) {
            r->spaces[i]->corners = NULL;
            r->spaces[i]->room = 0;
        }
    }
    if (!ok) {
        render_free(r);
        return NULL;
    }
    shade_begin();
    return r;
}

void render_free(struct renderer *r) {
    if (r == NULL) return;
    free_target(&r->screen);
    free_target(&r->shadows);
    for (int i = 0; i < MOST_THREADS; i++) {
        if (r->spaces[i]) free(r->spaces[i]->corners);
        free(r->spaces[i]);
    }
    free(r->shadow_depth);
    free(r->order);
    free(r->distances);
    free(r);
}

bool render_frame(struct renderer *r, const struct view *v, const struct draw *draws, int count,
                  uint32_t *out, int pitch, struct render_counts *counts) {
    r->view = v;
    r->draws = draws;
    r->out = out;
    r->pitch = pitch;
    if (r->quality.shadows) {
        r->shadow_map.right = unit(cross(v->light.y > 0.99f ? V3(1, 0, 0) : V3(0, 1, 0), v->light));
        r->shadow_map.up = cross(v->light, r->shadow_map.right);
        if (!place_all(r, &r->shadows, count)) return false;
        pool_run(r->pool, r->shadows.across * r->shadows.down, shadow_tile, r);
    }
    if (!place_all(r, &r->screen, count)) return false;
    pool_run(r->pool, r->screen.across * r->screen.down, screen_tile, r);
    *counts = (struct render_counts){ 0, 0 };
    for (int i = 0; i < pool_threads(r->pool); i++) {
        counts->triangles += r->screen.shares[i].in_view;
        counts->drawn += r->screen.shares[i].count;
    }
    return !r->no_memory;
}
