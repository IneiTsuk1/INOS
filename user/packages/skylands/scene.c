#include "scene.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "build.h"

#define FULL_TURN 6.2831853f
#define MOST_MESHES 700
#define MOST_MODELS 80
#define PIECE 1500                      /* triangles in a mesh, at most */
#define SEA (-75)

/* The same thing in up to three finenesses: which one is drawn depends on how far away it is. */
struct model { int first, pieces; };
enum motion { STILL, HOVERS, TURNS, FLIES };
struct thing {
    int models[3];                      /* the finest first; -1: nothing is drawn from there on */
    float until[2];                     /* how far away the first and the second are used */
    struct v3 at;
    float yaw, size, phase;
    enum motion motion;
};

enum ground { GRASS, SNOW, SAND, WOODS };
struct island {
    struct v3 at;
    float radius, depth, hills, flat;   /* flat: so far around the middle there are no hills */
    enum ground ground;
};

struct scene {
    int detail;
    struct mesh meshes[MOST_MESHES];
    int mesh_count;
    struct model models[MOST_MODELS];
    int model_count;
    struct thing *things;
    int thing_count, thing_room;
    struct draw *draws;
    int draw_room;
    uint32_t random;
    bool failed;
};

static const struct island islands[] = {
    { { 0, 0, 0 },      44, 40, 9,  26, GRASS },        /* the village */
    { { 78, 6, 22 },    22, 24, 4,  7,  GRASS },        /* the windmill */
    { { -74, 13, 34 },  24, 27, 3,  17, SAND },         /* the temple */
    { { 24, -14, 84 },  21, 22, 7,  0,  WOODS },
    { { -38, 20, -76 }, 27, 34, 26, 0,  SNOW },
    { { 58, 24, -62 },  15, 20, 4,  3,  GRASS },
    { { -98, -10, -26 }, 13, 16, 4, 0,  WOODS },
    { { 108, -8, -22 }, 12, 15, 3,  0,  GRASS },
};
#define ISLANDS ((int)(sizeof(islands) / sizeof(islands[0])))
enum { VILLAGE, MILL, TEMPLE, FOREST, PEAK, CRYSTALS };

static const struct v3 stone = { 0.36f, 0.33f, 0.29f }, pale = { 0.50f, 0.43f, 0.32f }, wood = { 0.20f, 0.11f, 0.055f },
                       roof = { 0.42f, 0.09f, 0.05f }, slate = { 0.09f, 0.12f, 0.20f }, lamp = { 1.0f, 0.50f, 0.14f },
                       mint = { 0.10f, 0.95f, 0.62f }, violet = { 0.55f, 0.28f, 1.0f };

/* ---- Keeping things ------------------------------------------------------------------- */

static float chance(struct scene *s) {
    s->random = s->random * 1664525u + 1013904223u;
    return (float)(s->random >> 8) / (float)0xFFFFFF;
}

static int keep_model(struct scene *s, struct build *b) {
    int pieces = build_done(b, &s->meshes[s->mesh_count], MOST_MESHES - s->mesh_count, PIECE);
    if (pieces == 0 || s->model_count == MOST_MODELS) {
        s->failed = true;
        s->mesh_count += pieces;
        return -1;
    }
    s->models[s->model_count] = (struct model){ s->mesh_count, pieces };
    s->mesh_count += pieces;
    return s->model_count++;
}

static void put(struct scene *s, struct thing thing) {
    if (s->thing_count == s->thing_room) {
        int room = s->thing_room ? 2 * s->thing_room : 256;
        struct thing *moved = realloc(s->things, (size_t)room * sizeof(*moved));
        if (moved == NULL) {
            s->failed = true;
            return;
        }
        s->things = moved;
        s->thing_room = room;
    }
    s->things[s->thing_count++] = thing;
}
static void put_one(struct scene *s, int model, struct v3 at) {
    put(s, (struct thing){ .models = { model, model, model }, .at = at, .size = 1 });
}

/* ---- The ground ------------------------------------------------------------------------- */

/* How far its edge is from the middle in the direction of (x, z). */
static float edge_of(const struct island *l, float x, float z) {
    float r = sqrtf(x * x + z * z) + 1e-4f, seed = l->at.x;
    float n = build_rough_noise(x / r * 1.5f + 20, seed, z / r * 1.5f + 20, 5);
    return l->radius * (0.78f + 0.44f * n);
}

/* How high the ground is there, above the island's middle; at its edge it is 0. */
static float ground_at(const struct island *l, float x, float z) {
    float r = sqrtf(x * x + z * z), u = r / edge_of(l, x, z);
    if (u >= 1) return 0;
    float u2 = u * u, rim = 1 - u2 * u2 * u2;
    float n = build_rough_noise(x * 0.055f + 40, l->at.x, z * 0.055f + 40, 11);
    float hills = l->hills * (n * 1.5f - 0.35f) * (1 - u2) * smooth(l->flat * 0.85f, l->flat + 9, r);
    if (l->ground == SNOW) {                    /* one mountain */
        float ridges = build_rough_noise(x * 0.13f + 7, 0, z * 0.13f + 7, 21) - 0.5f;
        hills = l->hills * powf(1 - u, 1.5f) * (1.15f + 0.9f * ridges) + ridges * 3 * (1 - u2);
    }
    return rim * 1.8f + hills;
}
static struct v3 on_ground(const struct island *l, float x, float z) {
    return add(l->at, V3(x, ground_at(l, x, z), z));
}

static struct v3 ground_colour(const struct island *l, struct v3 at, float slope, float u) {
    float n = build_rough_noise(at.x * 0.16f, 3, at.z * 0.16f, 31);
    struct v3 grass = mix3(V3(0.075f, 0.17f, 0.030f), V3(0.20f, 0.30f, 0.065f), n), rock = scale(stone, 0.55f + 0.7f * n);
    if (l->ground == WOODS) grass = scale(grass, 0.75f);
    if (l->ground == SAND) grass = mix3(V3(0.42f, 0.34f, 0.20f), V3(0.22f, 0.27f, 0.09f), smooth(0.45f, 0.62f, n));
    struct v3 colour = mix3(rock, grass, smooth(0.66f, 0.82f, slope));
    if (l->ground == SNOW) {
        float snow = smooth(5, 9, at.y + 6 * n) * smooth(0.42f, 0.62f, slope);
        colour = mix3(mix3(rock, colour, 0.5f), V3(0.80f, 0.86f, 0.95f), snow);
    }
    if (l == &islands[VILLAGE]) {               /* the road around the castle, and to the bridges */
        float r = sqrtf(at.x * at.x + at.z * at.z), road = 1 - smooth(0.9f, 1.9f, fabsf(r - 15.5f + 2 * (n - 0.5f)));
        if (r > 15) {
            for (int i = MILL; i <= TEMPLE; i++) {
                struct v3 way = unit(V3(islands[i].at.x, 0, islands[i].at.z));
                float along = at.x * way.x + at.z * way.z, off = fabsf(at.x * way.z - at.z * way.x);
                if (along > 0) road = larger(road, 1 - smooth(0.8f, 1.7f, off + n - 0.5f));
            }
        }
        colour = mix3(colour, V3(0.34f, 0.26f, 0.16f), road);
    }
    return mix3(colour, V3(0.24f, 0.17f, 0.09f), smooth(0.93f, 1, u) * 0.8f);
}

static int island_model(struct scene *s, const struct island *l, int sectors) {
    struct build b = { 0 };
    int rings = sectors / 3;
    /* The top, and then below, from the edge down to the tip. */
    for (int under = 0; under < 2; under++) {
        int first = b.corner_count, first_index = b.index_count;
        for (int i = 0; i <= rings; i++) {
            float u = (float)i / (float)rings;
            if (!under) u = 1 - (1 - u) * (1 - u) * 0.4f - (1 - u) * 0.6f;      /* closer together at the edge */
            for (int j = 0; j <= sectors; j++) {
                float angle = FULL_TURN * (float)(j % sectors) / (float)sectors, c = cosf(angle), w = sinf(angle);
                float edge = edge_of(l, c, w);
                struct v3 at = V3(c * edge * u, 0, w * edge * u);
                if (under) {
                    float n = build_rough_noise(at.x * 0.10f + 9, l->at.z, at.z * 0.10f + 9, 41);
                    float spikes = build_noise(at.x * 0.33f + 5, l->at.z, at.z * 0.33f + 5, 51);
                    at.y = -l->depth * powf(1 - u, 0.72f) * (0.35f + 0.95f * n) - 3.5f * spikes * smooth(0, 0.12f, 1 - u);
                } else {
                    at.y = ground_at(l, at.x, at.z);
                }
                build_corner(&b, at, V3(0, under ? -1 : 1, 0), V3(0, 0, 0), 0);
            }
        }
        if (b.failed) break;
        for (int i = 0; i < rings; i++) {
            for (int j = 0; j < sectors; j++) {
                uint32_t k = (uint32_t)(first + i * (sectors + 1) + j), next = k + (uint32_t)sectors + 1;
                if (i > 0) build_triangle(&b, k, k + 1, next + 1);
                build_triangle(&b, k, next + 1, next);
            }
        }
        build_smooth(&b, first, first_index);
        for (int i = first; i < b.corner_count; i++) {
            struct corner *p = &b.corners[i];
            int in_ring = (i - first) % (sectors + 1);
            if (in_ring == sectors) p->normal = b.corners[i - sectors].normal = unit(add(p->normal, b.corners[i - sectors].normal));
        }
        for (int i = first; i < b.corner_count; i++) {
            struct corner *p = &b.corners[i];
            float u = sqrtf(p->at.x * p->at.x + p->at.z * p->at.z) / edge_of(l, p->at.x, p->at.z);
            if (under) {                        /* layers of rock, darker further down */
                float bend = build_noise(p->at.x * 0.12f, p->at.y * 0.1f, p->at.z * 0.12f, 61) * 5;
                float layer = build_noise(0, (p->at.y + bend) * 0.75f, 0, 71);
                struct v3 rock = mix3(V3(0.20f, 0.145f, 0.10f), V3(0.40f, 0.33f, 0.25f), smooth(0.2f, 0.8f, layer));
                p->colour = scale(rock, 0.45f + 0.55f * smooth(-l->depth, 0, p->at.y));
            } else {
                p->colour = ground_colour(l, p->at, p->normal.y, u);
            }
        }
    }
    return keep_model(s, &b);
}

static void make_islands(struct scene *s) {
    static const int finest[] = { 72, 132, 216 };
    for (int i = 0; i < ISLANDS; i++) {
        const struct island *l = &islands[i];
        int sectors = (int)((float)finest[s->detail] * (l->radius > 30 ? 1.25f : 1)) / 6 * 6;
        struct thing t = { .at = l->at, .size = 1, .until = { 1.3f * l->radius + 25, 1.3f * l->radius + 90 } };
        t.models[0] = island_model(s, l, sectors);
        t.models[1] = island_model(s, l, sectors / 12 * 6);
        t.models[2] = island_model(s, l, sectors / 18 * 6);
        put(s, t);
    }
}

/* ---- Trees and rocks ----------------------------------------------------------------------- */

static int pine_model(struct scene *s, int sides, int layers, bool snowy) {
    struct build b = { 0 };
    struct v3 green = snowy ? V3(0.35f, 0.44f, 0.45f) : V3(0.045f, 0.13f, 0.045f), dark = V3(0.018f, 0.055f, 0.022f);
    if (sides > 5) {
        struct ring trunk[] = { { 0.13f, -0.3f, wood, 0 }, { 0.09f, 0.7f, wood, 0 } };
        build_turned(&b, V3(0, 0, 0), trunk, 2, 5);
    }
    for (int i = 0; i < layers; i++) {
        float t = (float)i / (float)layers, low = 0.4f + 2.1f * t, wide = 0.85f * (1 - t * 0.68f);
        struct ring cone[] = { { 0, low + 0.15f, dark, 0 }, { wide, low, dark, 0 }, { 0, low + 2.6f / (float)layers + 0.4f, green, 0 } };
        build_turned(&b, V3(0, 0, 0), cone, 3, sides);
    }
    return keep_model(s, &b);
}

static int round_tree_model(struct scene *s, int sides, int blobs) {
    struct build b = { 0 };
    struct v3 green = V3(0.13f, 0.22f, 0.045f);
    struct ring trunk[] = { { 0.15f, -0.3f, wood, 0 }, { 0.10f, 1.2f, wood, 0 } };
    build_turned(&b, V3(0, 0, 0), trunk, 2, sides > 6 ? 6 : 3);
    build_blob(&b, V3(0, 1.8f, 0), V3(0.95f, 0.85f, 0.95f), 0.28f, 3, green, sides);
    for (int i = 1; i < blobs; i++) {
        float angle = 2.4f * (float)i;
        build_blob(&b, V3(0.6f * cosf(angle), 1.5f + 0.25f * (float)i, 0.6f * sinf(angle)), V3(0.55f, 0.5f, 0.55f), 0.25f, 5 + i,
                   scale(green, 0.9f + 0.1f * (float)i), sides * 3 / 4 / 2 * 2);
    }
    return keep_model(s, &b);
}

static void make_trees(struct scene *s) {
    static const float how_many[] = { 0.4f, 1, 1.6f };
    static const int wanted[ISLANDS] = { 170, 40, 22, 190, 70, 26, 50, 32 };
    int pines[2][3], rounds[3];
    for (int snowy = 0; snowy < 2; snowy++) {
        pines[snowy][0] = pine_model(s, 7 + 3 * s->detail, 3 + s->detail / 2, snowy);
        pines[snowy][1] = pine_model(s, 5, 2, snowy);
        pines[snowy][2] = pine_model(s, 4, 1, snowy);
    }
    rounds[0] = round_tree_model(s, 8 + 2 * s->detail, 3);
    rounds[1] = round_tree_model(s, 6, 2);
    rounds[2] = round_tree_model(s, 4, 1);
    for (int i = 0; i < ISLANDS; i++) {
        const struct island *l = &islands[i];
        int left = (int)((float)wanted[i] * how_many[s->detail]);
        for (int tries = 0; left > 0 && tries < 20000; tries++) {
            float angle = chance(s) * FULL_TURN, r = sqrtf(chance(s)) * l->radius, x = r * cosf(angle), z = r * sinf(angle);
            bool grove = build_noise(x * 0.12f + 3, l->at.x, z * 0.12f + 3, 81) > (l->ground == WOODS ? 0.25f : 0.46f);
            if (!grove || r < l->flat || r > 0.90f * edge_of(l, x, z)) continue;
            float here = ground_at(l, x, z), slope = fabsf(ground_at(l, x + 0.5f, z) - here) + fabsf(ground_at(l, x, z + 0.5f) - here);
            if (slope > 0.55f || (l->ground == SNOW && here > 11)) continue;
            bool on_road = false;               /* to the bridges */
            for (int j = MILL; i == VILLAGE && j <= TEMPLE; j++) {
                struct v3 way = unit(V3(islands[j].at.x, 0, islands[j].at.z));
                on_road |= x * way.x + z * way.z > 0 && fabsf(x * way.z - z * way.x) < 2.6f;
            }
            if (on_road) continue;
            bool pine = l->ground == SNOW || chance(s) < (l->ground == WOODS ? 0.75f : 0.35f);
            const int *models = pine ? pines[l->ground == SNOW] : rounds;
            struct thing t = { .models = { models[0], models[1], models[2] }, .until = { 34, 85 }, .yaw = angle * 7,
                               .at = add(l->at, V3(x, here, z)), .size = (pine ? 1.0f : 0.95f) * (0.75f + 0.7f * chance(s)) };
            put(s, t);
            left--;
        }
    }
}

/* Small ones, which hang in the air around the islands. */
static void make_rocks(struct scene *s) {
    int models[3][2];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 2; j++) {
            struct build b = { 0 };
            build_blob(&b, V3(0, 0, 0), V3(1, 1.25f, 0.9f), 0.55f, 90 + i, scale(stone, 0.9f), j ? 8 : 14 + 4 * s->detail);
            models[i][j] = keep_model(s, &b);
        }
    }
    for (int i = 0; i < 60; i++) {
        const struct island *l = &islands[i % ISLANDS];
        float angle = chance(s) * FULL_TURN, r = l->radius * (1.12f + 0.4f * chance(s)), size = 0.35f + 1.5f * chance(s) * chance(s);
        struct v3 at = add(l->at, V3(r * cosf(angle), -2 - 13 * chance(s), r * sinf(angle)));
        const int *m = models[i % 3];
        put(s, (struct thing){ .models = { m[0], m[1], m[1] }, .until = { 40, 80 }, .at = at, .yaw = angle * 5, .size = size,
                               .phase = angle, .motion = HOVERS });
    }
}

/* ---- What people built ------------------------------------------------------------------------ */

/* A house whose front looks along -z. */
static int house_model(struct scene *s, struct v3 walls, struct v3 tiles, float wide, float high) {
    struct build b = { 0 };
    float deep = 1.25f, top = high + 1.15f, over = 0.22f;
    build_box(&b, V3(0, high / 2 - 0.3f, 0), V3(wide, high / 2 + 0.3f, deep), 0, walls, 0);
    for (int side = -1; side <= 1; side += 2) {
        float z = (float)side * deep, eave = z + (float)side * over, x = wide + over, low = high - over * 1.15f / deep;
        struct v3 up = V3(0, 0.09f, 0);
        build_face(&b, V3(-x, low, eave), V3(x, low, eave), V3(x, top, 0), V3(-x, top, 0), V3(0, 1, (float)side), tiles, 0);
        build_face(&b, add(V3(-x, low, eave), up), add(V3(x, low, eave), up), add(V3(x, top, 0), up), add(V3(-x, top, 0), up),
                   V3(0, 1, (float)side), tiles, 0);
        build_face(&b, V3(-x, low, eave), V3(x, low, eave), V3(x, low + 0.09f, eave), V3(-x, low + 0.09f, eave), V3(0, 0, (float)side),
                   scale(tiles, 0.6f), 0);
        float end = (float)side * wide;         /* the wall under the roof's end */
        uint32_t i = build_corner(&b, V3(end, high, -deep), V3((float)side, 0, 0), walls, 0);
        build_corner(&b, V3(end, high, deep), V3((float)side, 0, 0), walls, 0);
        build_corner(&b, V3(end, top, 0), V3((float)side, 0, 0), walls, 0);
        if (!b.failed) build_triangle(&b, i, i + 1, i + 2);
        for (int j = -1; j <= 1; j++) {         /* windows, and the door */
            float at = (float)j * wide * 0.58f, off = z + (float)side * 0.02f;
            bool door = side < 0 && j == 0;
            float w = door ? 0.26f : 0.2f, y0 = door ? 0 : high * 0.42f, y1 = door ? high * 0.62f : high * 0.75f;
            build_face(&b, V3(at - w, y0, off), V3(at + w, y0, off), V3(at + w, y1, off), V3(at - w, y1, off), V3(0, 0, (float)side),
                       door ? wood : lamp, door ? 0 : 1);
        }
    }
    build_box(&b, V3(wide * 0.5f, top, 0.35f), V3(0.16f, 0.55f, 0.16f), 0, scale(stone, 0.8f), 0);
    return keep_model(s, &b);
}

/* A round tower with a pointed roof, and lit windows on its way up. */
static void tower(struct build *b, struct v3 at, float radius, float high, struct v3 cap, int sides) {
    float r = radius;
    struct v3 dark = scale(stone, 0.7f);
    struct ring rings[] = {
        { r * 1.25f, -2, dark, 0 }, { r * 1.12f, 0.8f, dark, 0 }, { r, 1.0f, pale, 0 }, { r * 0.92f, high, pale, 0 },
        { r * 1.2f, high + 0.5f, pale, 0 }, { r * 1.2f, high + 1.3f, pale, 0 }, { r * 1.0f, high + 1.3f, dark, 0 },
        { r * 1.32f, high + 1.35f, scale(cap, 0.6f), 0 }, { r * 0.5f, high + 1.35f + r * 1.6f, cap, 0 }, { 0, high + 1.35f + r * 3.2f, cap, 0 },
    };
    build_turned(b, at, rings, sizeof(rings) / sizeof(rings[0]), sides);
    for (int i = 0; i < (int)(high / 1.6f); i++) {
        float angle = 2.0f * (float)i + r, y = 2 + 1.5f * (float)i, off = r * (1 - 0.08f * y / high) + 0.03f;
        if (y > high - 0.8f) break;
        struct v3 out = V3(cosf(angle), 0, sinf(angle)), along = scale(V3(-out.z, 0, out.x), 0.16f), middle = add(at, add(scale(out, off), V3(0, y, 0)));
        struct v3 up = V3(0, 0.36f, 0);
        build_face(b, sub(sub(middle, along), up), sub(add(middle, along), up), add(add(middle, along), up), add(sub(middle, along), up), out, lamp, 1);
    }
}

static int castle_model(struct scene *s) {
    struct build b = { 0 };
    int sides = 12 + 10 * s->detail;
    tower(&b, V3(0, 0, 0), 2.6f, 13, slate, sides);
    build_box(&b, V3(0, 2.3f, 3.6f), V3(2.6f, 3.6f, 2.4f), 0, pale, 0);
    for (int i = 0; i < 5; i++) {               /* a wall with five towers */
        float a0 = FULL_TURN * ((float)i + 0.25f) / 5, a1 = a0 + FULL_TURN / 5, r = 9.5f;
        struct v3 p = V3(r * cosf(a0), 0, r * sinf(a0)), q = V3(r * cosf(a1), 0, r * sinf(a1)), middle = scale(add(p, q), 0.5f);
        struct v3 way = sub(q, p);
        float length = sqrtf(dot(way, way)) / 2, yaw = atan2f(way.z, way.x);
        tower(&b, p, 1.25f, 5.5f, i % 2 ? roof : slate, sides * 2 / 3);
        build_box(&b, add(middle, V3(0, 1.0f, 0)), V3(length, 2.6f, 0.45f), yaw, scale(pale, 0.85f), 0);
        for (float x = -length + 1.6f; x < length - 1.3f; x += 1.1f) {
            struct v3 at = add(middle, scale(way, x / (2 * length)));
            build_box(&b, add(at, V3(0, 3.85f, 0)), V3(0.3f, 0.3f, 0.45f), yaw, scale(pale, 0.85f), 0);
        }
    }
    return keep_model(s, &b);
}

static void make_village(struct scene *s) {
    const struct island *l = &islands[VILLAGE];
    int houses[4] = {
        house_model(s, V3(0.48f, 0.39f, 0.27f), roof, 1.7f, 1.7f), house_model(s, V3(0.52f, 0.46f, 0.40f), V3(0.30f, 0.12f, 0.06f), 1.5f, 2.3f),
        house_model(s, V3(0.50f, 0.46f, 0.38f), slate, 2.1f, 1.8f), house_model(s, V3(0.50f, 0.36f, 0.22f), roof, 1.4f, 1.5f),
    };
    put_one(s, castle_model(s), add(l->at, V3(0, 1.75f, 0)));
    for (int row = 0; row < 2; row++) {
        int count = row ? 15 : 9;
        for (int i = 0; i < count; i++) {
            float angle = FULL_TURN * ((float)i + 0.35f * (float)row) / (float)count + 0.1f * chance(s), r = row ? 20.5f + chance(s) : 12.6f;
            bool on_road = false;
            for (int j = MILL; j <= TEMPLE; j++) {
                struct v3 way = unit(V3(islands[j].at.x, 0, islands[j].at.z));
                on_road |= cosf(angle) * way.x + sinf(angle) * way.z > 0.975f;
            }
            if (on_road) continue;
            /* Both rows look at the road between them. */
            float yaw = FULL_TURN / 4 - angle + (row ? 0 : FULL_TURN / 2);
            put(s, (struct thing){ .models = { houses[(i * 3 + row) % 4], houses[(i * 3 + row) % 4], houses[(i * 3 + row) % 4] }, .yaw = yaw,
                                   .at = on_ground(l, r * cosf(angle), r * sinf(angle)), .size = 1 });
        }
    }
}

static void make_mill(struct scene *s) {
    const struct island *l = &islands[MILL];
    struct build b = { 0 };
    struct ring body[] = { { 2.7f, -1, stone, 0 }, { 2.4f, 1.2f, stone, 0 }, { 2.3f, 1.2f, pale, 0 }, { 1.6f, 7.5f, pale, 0 },
                           { 1.95f, 7.5f, wood, 0 }, { 1.7f, 8.2f, roof, 0 }, { 0, 10.2f, roof, 0 } };
    build_turned(&b, V3(0, 0, 0), body, 7, 12 + 8 * s->detail);
    for (int i = 0; i < 3; i++) {
        float y = 2.4f + 1.9f * (float)i, off = -(2.3f - 0.7f * (y - 1.2f) / 6.3f) - 0.02f;
        build_box(&b, V3(0, y, off), V3(0.24f, 0.4f, 0.06f), 0, lamp, 1);
    }
    build_box(&b, V3(0, 7.9f, -1.9f), V3(0.18f, 0.18f, 0.8f), 0, wood, 0);
    put_one(s, keep_model(s, &b), on_ground(l, 0, 0));
    /* The sails turn about z. */
    b = (struct build){ 0 };
    build_box(&b, V3(0, 0, -0.1f), V3(0.35f, 0.35f, 0.25f), 0, wood, 0);
    for (int i = 0; i < 4; i++) {
        float c = cosf(FULL_TURN * (float)i / 4), w = sinf(FULL_TURN * (float)i / 4);
        struct v3 along = V3(c, w, 0), side = V3(-w, c, 0);
        for (int face = -1; face <= 1; face += 2) {
            struct v3 out = V3(0, 0, (float)face), off = V3(0, 0, 0.05f * (float)face);
#define AT(a, x) add(off, add(scale(along, a), scale(side, x)))
            build_face(&b, AT(0, -0.09f), AT(5.6f, -0.09f), AT(5.6f, 0.09f), AT(0, 0.09f), out, wood, 0);
            for (int j = 0; j < 5; j++) {
                float a = 1.1f + 0.9f * (float)j;
                build_face(&b, AT(a, 0.12f), AT(a + 0.78f, 0.12f), AT(a + 0.78f, 1.15f), AT(a, 1.15f), out, V3(0.72f, 0.66f, 0.54f), 0);
            }
#undef AT
        }
    }
    int sails = keep_model(s, &b);
    put(s, (struct thing){ .models = { sails, sails, sails }, .at = add(on_ground(l, 0, 0), V3(0, 7.9f, -2.75f)), .size = 1, .motion = TURNS });
}

static void make_temple(struct scene *s) {
    const struct island *l = &islands[TEMPLE];
    struct build b = { 0 };
    int sides = 8 + 6 * s->detail;
    struct v3 marble = V3(0.70f, 0.66f, 0.58f);
    struct ring steps[] = { { 9.6f, -1, marble, 0 }, { 9.6f, 0.35f, marble, 0 }, { 8.9f, 0.35f, marble, 0 }, { 8.9f, 0.7f, marble, 0 },
                            { 8.2f, 0.7f, marble, 0 }, { 8.2f, 1.05f, marble, 0 }, { 0, 1.05f, scale(marble, 0.8f), 0 } };
    build_turned(&b, V3(0, 0, 0), steps, 7, 5 * sides);
    struct ring column[] = { { 0.72f, 1.0f, marble, 0 }, { 0.72f, 1.35f, marble, 0 }, { 0.50f, 1.5f, marble, 0 }, { 0.42f, 6.4f, marble, 0 },
                             { 0.70f, 6.8f, marble, 0 }, { 0.70f, 7.1f, marble, 0 } };
    for (int i = 0; i < 12; i++) {
        float angle = FULL_TURN * ((float)i + 0.5f) / 12;
        build_turned(&b, V3(6.8f * cosf(angle), 0, 6.8f * sinf(angle)), column, 6, sides);
    }
    struct ring top[] = { { 6.0f, 7.9f, marble, 0 }, { 6.0f, 7.0f, marble, 0 }, { 7.7f, 7.0f, marble, 0 }, { 7.7f, 7.9f, marble, 0 },
                          { 8.1f, 8.0f, marble, 0 }, { 8.1f, 8.3f, marble, 0 }, { 6.6f, 8.9f, marble, 0 }, { 6.0f, 8.9f, marble, 0 },
                          { 6.0f, 7.9f, marble, 0 } };
    build_turned(&b, V3(0, 0, 0), top, 9, 5 * sides);
    struct ring crystal[] = { { 0, 1.5f, mint, 1.2f }, { 0.9f, 3.0f, mint, 1.2f }, { 0, 5.4f, mint, 1.2f } };
    build_turned(&b, V3(0, 0, 0), crystal, 3, 6);
    put_one(s, keep_model(s, &b), on_ground(l, 0, 0));
}

/* On an island of their own, and hanging below the others. */
static void make_crystals(struct scene *s) {
    int models[2];
    for (int i = 0; i < 2; i++) {
        struct build b = { 0 };
        struct v3 light = i ? violet : mint, dark = scale(light, 0.45f);
        for (int j = 0; j < 5; j++) {
            float angle = 2.5f * (float)j, r = j ? 0.75f : 0, high = j ? 1.6f + 0.35f * (float)j : 3.8f, thick = j ? 0.28f : 0.45f;
            struct ring spike[] = { { thick * 0.7f, -0.6f, dark, 0.5f }, { thick, high * 0.7f, light, 0.9f }, { 0, high, light, 1.3f } };
            build_turned(&b, V3(r * cosf(angle), 0, r * sinf(angle)), spike, 3, 6);
        }
        models[i] = keep_model(s, &b);
    }
    for (int i = 0; i < 11; i++) {
        const struct island *l = &islands[CRYSTALS];
        float angle = FULL_TURN * (float)i / 11, r = i % 3 ? 7.5f : 3.4f;
        int m = models[i % 2];
        put(s, (struct thing){ .models = { m, m, m }, .at = on_ground(l, r * cosf(angle), r * sinf(angle)), .yaw = angle * 3,
                               .size = 0.8f + 0.7f * chance(s) });
    }
    for (int i = 0; i < 22; i++) {              /* these are upside down: a size below 0 turns them about */
        const struct island *l = &islands[i % 5];
        float angle = 2.4f * (float)i, r = l->radius * (0.25f + 0.4f * chance(s)), x = r * cosf(angle), z = r * sinf(angle);
        float u = r / edge_of(l, x, z), n = build_rough_noise(x * 0.10f + 9, l->at.z, z * 0.10f + 9, 41);
        float spikes = build_noise(x * 0.33f + 5, l->at.z, z * 0.33f + 5, 51);
        float y = -l->depth * powf(1 - u, 0.72f) * (0.35f + 0.95f * n) - 3.5f * spikes * smooth(0, 0.12f, 1 - u);
        int m = models[i % 2];
        put(s, (struct thing){ .models = { m, m, m }, .at = add(l->at, V3(x, y + 0.5f, z)), .yaw = angle, .size = -(0.8f + 0.8f * chance(s)) });
    }
}

/* From one island's edge to another's, hanging a little. */
static void make_bridge(struct scene *s, const struct island *from, const struct island *to) {
    struct v3 way = unit(V3(to->at.x - from->at.x, 0, to->at.z - from->at.z));
    float r0 = 0.95f * edge_of(from, way.x, way.z), r1 = 0.95f * edge_of(to, -way.x, -way.z);
    struct v3 p = add(on_ground(from, way.x * r0, way.z * r0), V3(0, 0.12f, 0)), q = add(on_ground(to, -way.x * r1, -way.z * r1), V3(0, 0.12f, 0));
    struct v3 side = V3(-way.z, 0, way.x), before = p;
    struct build b = { 0 };
    float length = sqrtf(dot(sub(q, p), sub(q, p))), yaw = atan2f(way.z, way.x);
    int planks = (int)(length / 0.55f);
    for (int i = 0; i <= planks; i++) {
        float t = (float)i / (float)planks;
        struct v3 at = add(mix3(p, q, t), V3(0, -0.45f * length * 0.25f * 4 * t * (1 - t) * 0.5f, 0));
        build_box(&b, at, V3(0.21f, 0.06f, 1.0f), yaw, scale(wood, 0.9f + 0.4f * chance(s)), 0);
        for (int k = -1; k <= 1; k += 2) {
            struct v3 off = add(scale(side, (float)k * 0.95f), V3(0, 1.0f, 0)), a = add(before, off), c = add(at, off);
            struct v3 low = V3(0, -0.08f, 0), out = scale(side, (float)k);
            if (i) build_face(&b, a, c, add(c, low), add(a, low), out, wood, 0);
            if (i) build_face(&b, a, c, add(c, low), add(a, low), scale(out, -1), wood, 0);
            if (i % 5 == 0) build_box(&b, add(at, add(scale(side, (float)k * 0.95f), V3(0, 0.5f, 0))), V3(0.05f, 0.55f, 0.05f), yaw, wood, 0);
            if (i % 15 == 0) build_box(&b, add(c, V3(0, 0.22f, 0)), V3(0.12f, 0.16f, 0.12f), yaw, lamp, 1.4f);
        }
        before = at;
    }
    put_one(s, keep_model(s, &b), V3(0, 0, 0));
}

/* It flies along x. */
static void make_airship(struct scene *s) {
    struct build b = { 0 };
    struct v3 red = V3(0.55f, 0.10f, 0.06f), cream = V3(0.72f, 0.62f, 0.45f);
    int rings = 10 + 6 * s->detail, sides = 12 + 8 * s->detail, first = 0;
    for (int i = 0; i <= rings; i++) {
        float t = (float)i / (float)rings, along = -cosf(t * FULL_TURN / 2), wide = powf(larger(1 - along * along, 0), 0.62f);
        for (int j = 0; j <= sides; j++) {
            float angle = FULL_TURN * (float)(j % sides) / (float)sides;
            build_corner(&b, V3(along * 7.5f, wide * 2.5f * cosf(angle), wide * 2.5f * sinf(angle)),
                         V3(along * 0.5f, cosf(angle), sinf(angle)), j * 8 / sides % 2 ? red : cream, 0);
        }
    }
    for (int i = 0; !b.failed && i < rings; i++) {
        for (int j = 0; j < sides; j++) {
            uint32_t k = (uint32_t)(first + i * (sides + 1) + j), next = k + (uint32_t)sides + 1;
            if (i > 0) build_triangle(&b, k, k + 1, next + 1);
            if (i < rings - 1) build_triangle(&b, k, next + 1, next);
        }
    }
    build_smooth(&b, 0, 0);
    build_box(&b, V3(0.4f, -3.2f, 0), V3(2.0f, 0.5f, 0.65f), 0, wood, 0);
    build_box(&b, V3(0.4f, -2.95f, 0), V3(1.7f, 0.16f, 0.68f), 0, lamp, 1.2f);
    build_box(&b, V3(-6.6f, 0, 0), V3(1.0f, 2.3f, 0.08f), 0, red, 0);
    build_box(&b, V3(-6.6f, 0, 0), V3(1.0f, 0.08f, 2.3f), 0, red, 0);
    for (int i = 0; i < 4; i++) {
        build_box(&b, V3(i % 2 ? 1.9f : -1.1f, -2.6f, i / 2 ? 0.55f : -0.55f), V3(0.04f, 0.5f, 0.04f), 0, wood, 0);
    }
    int m = keep_model(s, &b);
    put(s, (struct thing){ .models = { m, m, m }, .size = 1, .motion = FLIES });
    put(s, (struct thing){ .models = { m, m, m }, .size = 0.6f, .phase = 2.6f, .motion = FLIES });
}

struct scene *scene_new(int detail) {
    struct scene *s = calloc(1, sizeof(*s));
    if (s == NULL) return NULL;
    s->detail = detail < 0 ? 0 : detail > 2 ? 2 : detail;
    s->random = 20261231;                       /* the same islands each time */
    make_islands(s);
    make_village(s);
    make_mill(s);
    make_temple(s);
    make_crystals(s);
    make_bridge(s, &islands[VILLAGE], &islands[MILL]);
    make_bridge(s, &islands[VILLAGE], &islands[TEMPLE]);
    make_airship(s);
    make_rocks(s);
    make_trees(s);
    for (int i = 0; !s->failed && i < s->thing_count; i++) {
        int most = 0;
        for (int j = 0; j < 3; j++) {
            int pieces = s->models[s->things[i].models[j]].pieces;
            if (pieces > most) most = pieces;
        }
        s->draw_room += most;
    }
    if (!s->failed) s->draws = malloc((size_t)s->draw_room * sizeof(struct draw));
    if (s->draws) return s;
    scene_free(s);
    return NULL;
}

void scene_free(struct scene *s) {
    if (s == NULL) return;
    for (int i = 0; i < s->mesh_count; i++) {
        free(s->meshes[i].corners);
        free(s->meshes[i].indices);
    }
    free(s->things);
    free(s->draws);
    free(s);
}

/* ---- The flight -------------------------------------------------------------------------------- */

/* A part goes around `middle`, from one angle, distance and height to another. */
static const struct {
    const char *name;
    struct v3 middle;
    float angle[2], far[2], high[2];
    struct v3 to[2];                    /* what the camera looks at */
    float zoom, hour[2];                /* the hour goes from 0, the afternoon, to 1, the night */
} parts[SCENE_PARTS] = {
    { "Skylands", { 0, 0, 0 }, { 0.85f, 0.50f }, { 190, 98 }, { 42, 20 }, { { 0, 4, 0 }, { 6, 3, 0 } }, 1.55f, { 0, 0.12f } },
    { "The village", { 0, 0, 0 }, { 2.6f, 4.1f }, { 35, 27 }, { 17, 8.5f }, { { 0, 6, 0 }, { 0, 7, 0 } }, 1.25f, { 0.14f, 0.26f } },
    { "The windmill", { 78, 6, 22 }, { -2.4f, -1.0f }, { 27, 19 }, { 7, 14 }, { { 76, 13, 20 }, { 78, 13, 21 } }, 1.35f, { 0.30f, 0.40f } },
    { "The temple at sunset", { -74, 13, 34 }, { -0.55f, 0.28f }, { 29, 25 }, { 10, 8.5f }, { { -75, 19, 34 }, { -76, 19.5f, 33 } }, 1.2f, { 0.52f, 0.66f } },
    { "Below", { 0, 0, 0 }, { 1.45f, 2.25f }, { 92, 70 }, { -34, -22 }, { { 0, -8, 0 }, { -10, 0, -8 } }, 1.2f, { 0.72f, 0.84f } },
    { "Northern lights", { 0, 0, 0 }, { 1.0f, 1.55f }, { 62, 118 }, { 13, 12 }, { { 0, 18, 0 }, { -6, 46, 0 } }, 1.02f, { 0.95f, 1 } },
};

const char *scene_part_name(int part) {
    return parts[part].name;
}

static void light_at(float hour, struct view *v) {
    float day = 1 - smooth(0.25f, 0.55f, hour), night = smooth(0.62f, 0.90f, hour), dusk = larger(1 - day - night, 0);
    float high = 0.80f - 1.25f * hour + 0.18f * smooth(0.45f, 0.6f, hour);     /* the sun's height, as an angle */
    v->sun = V3(-0.95f * cosf(high), sinf(high), 0.31f * cosf(high));
    v->night = night;
    v->zenith = add(scale(V3(0.085f, 0.23f, 0.60f), day), add(scale(V3(0.085f, 0.10f, 0.30f), dusk), scale(V3(0.0035f, 0.0065f, 0.022f), night)));
    v->horizon = add(scale(V3(0.50f, 0.66f, 0.86f), day), add(scale(V3(0.85f, 0.38f, 0.20f), dusk), scale(V3(0.012f, 0.030f, 0.058f), night)));
    v->glare = add(scale(V3(1.0f, 0.90f, 0.70f), day), scale(V3(1.5f, 0.55f, 0.16f), dusk));
    float shines = smooth(-0.10f, 0.10f, high);
    if (shines > 0) {                           /* its light comes from a little higher, or the shadows had no end */
        float from = larger(high, 0.16f);
        v->light = V3(-0.95f * cosf(from), sinf(from), 0.31f * cosf(from));
        v->light_colour = scale(add(scale(V3(2.7f, 2.45f, 2.05f), day), scale(V3(2.5f, 1.15f, 0.42f), 1 - day)), shines);
    } else {                                    /* the moon */
        v->light = V3(0.48f, 0.62f, 0.62f);
        v->light_colour = scale(V3(0.17f, 0.25f, 0.38f), smooth(-0.10f, -0.22f, high));
    }
    v->light = unit(v->light);
    v->sun = unit(v->sun);
}

static void look_at(float seconds, struct view *v) {
    int part = (int)(seconds / SCENE_PART_SECONDS);
    if (part < 0) part = 0;
    if (part >= SCENE_PARTS) part = SCENE_PARTS - 1;
    float t = clamp01(seconds / SCENE_PART_SECONDS - (float)part), angle = mix(parts[part].angle[0], parts[part].angle[1], t);
    float far = mix(parts[part].far[0], parts[part].far[1], t);
    v->eye = add(parts[part].middle, V3(far * cosf(angle), mix(parts[part].high[0], parts[part].high[1], t), far * sinf(angle)));
    v->forward = unit(sub(mix3(parts[part].to[0], parts[part].to[1], t), v->eye));
    v->right = unit(cross(v->forward, V3(0, 1, 0)));
    v->up = cross(v->right, v->forward);
    v->zoom = parts[part].zoom;
    light_at(mix(parts[part].hour[0], parts[part].hour[1], t), v);
}

/* Where the thing is now, and how it is turned. */
static struct draw move(const struct thing *t, float seconds) {
    struct draw d = { .at = t->at, .size = t->size };
    float yaw = t->yaw;
    if (t->motion == HOVERS) {
        d.at.y += 0.5f * sinf(seconds * 0.7f + t->phase * 9);
        yaw += seconds * 0.12f;
    } else if (t->motion == FLIES) {
        float angle = t->phase + seconds * 0.055f, r = 58 + 6 * t->phase;
        d.at = V3(r * cosf(angle), 25 + 5 * t->phase + 1.2f * sinf(seconds * 0.4f), r * sinf(angle));
        yaw = -angle - FULL_TURN / 4;
    }
    float c = cosf(yaw), s = sinf(yaw);
    d.turn[0] = V3(c, 0, -s);
    d.turn[1] = V3(0, 1, 0);
    d.turn[2] = V3(s, 0, c);
    if (t->motion == TURNS) {
        c = cosf(seconds * 0.9f);
        s = sinf(seconds * 0.9f);
        d.turn[0] = V3(c, s, 0);
        d.turn[1] = V3(-s, c, 0);
    }
    if (t->size < 0) {                          /* upside down: turned half about x */
        d.size = -t->size;
        d.turn[1] = scale(d.turn[1], -1);
        d.turn[2] = scale(d.turn[2], -1);
    }
    return d;
}

void scene_at(struct scene *s, float seconds, struct view *v, const struct draw **draws, int *count) {
    static const float further[] = { 0.6f, 1, 1.7f };
    memset(v, 0, sizeof(*v));
    look_at(seconds, v);
    v->seconds = seconds;
    v->middle = V3(0, 0, 0);
    v->reach = 132;
    v->sea = SEA;
    *count = 0;
    *draws = s->draws;
    for (int i = 0; i < s->thing_count; i++) {
        const struct thing *t = &s->things[i];
        struct draw d = move(t, seconds);
        struct v3 to = sub(d.at, v->eye);
        float distance = sqrtf(dot(to, to)) / (v->zoom * further[s->detail]);
        const struct model *m = &s->models[t->models[t->until[0] == 0 || distance < t->until[0] ? 0 : distance < t->until[1] ? 1 : 2]];
        for (int j = 0; j < m->pieces; j++) {
            d.mesh = &s->meshes[m->first + j];
            s->draws[(*count)++] = d;
        }
    }
}
