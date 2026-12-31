#include "build.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FULL_TURN 6.2831853f

static bool grow(struct build *b, void **items, int count, int more, int *room, size_t size) {
    if (b->failed) return false;
    if (count + more <= *room) return true;
    int wanted = *room ? *room * 2 : 256;
    while (wanted < count + more) wanted *= 2;
    void *moved = realloc(*items, (size_t)wanted * size);
    if (moved == NULL) {
        b->failed = true;
        return false;
    }
    *items = moved;
    *room = wanted;
    return true;
}

uint32_t build_corner(struct build *b, struct v3 at, struct v3 normal, struct v3 colour, float glow) {
    if (!grow(b, (void **)&b->corners, b->corner_count, 1, &b->corner_room, sizeof(struct corner))) return 0;
    b->corners[b->corner_count] = (struct corner){ at, normal, colour, glow };
    return (uint32_t)b->corner_count++;
}

void build_triangle(struct build *b, uint32_t i, uint32_t j, uint32_t k) {
    if (!grow(b, (void **)&b->indices, b->index_count, 3, &b->index_room, sizeof(uint32_t))) return;
    const struct corner *c = b->corners;
    struct v3 out = cross(sub(c[j].at, c[i].at), sub(c[k].at, c[i].at));
    bool wrong = dot(out, add(c[i].normal, add(c[j].normal, c[k].normal))) < 0;
    b->indices[b->index_count++] = i;
    b->indices[b->index_count++] = wrong ? k : j;
    b->indices[b->index_count++] = wrong ? j : k;
}

void build_face(struct build *b, struct v3 p, struct v3 q, struct v3 r, struct v3 s, struct v3 out, struct v3 colour, float glow) {
    struct v3 normal = unit(cross(sub(q, p), sub(s, p)));
    if (dot(normal, out) < 0) normal = scale(normal, -1);
    uint32_t i = build_corner(b, p, normal, colour, glow);
    build_corner(b, q, normal, colour, glow);
    build_corner(b, r, normal, colour, glow);
    build_corner(b, s, normal, colour, glow);
    if (b->failed) return;
    build_triangle(b, i, i + 1, i + 2);
    build_triangle(b, i, i + 2, i + 3);
}

void build_box(struct build *b, struct v3 middle, struct v3 half, float yaw, struct v3 colour, float glow) {
    float c = cosf(yaw), s = sinf(yaw);
    struct v3 axis[3] = { V3(c, 0, s), V3(0, 1, 0), V3(-s, 0, c) };
    float size[3] = { half.x, half.y, half.z };
    for (int i = 0; i < 3; i++) {
        struct v3 u = scale(axis[(i + 1) % 3], size[(i + 1) % 3]), w = scale(axis[(i + 2) % 3], size[(i + 2) % 3]);
        for (int side = -1; side <= 1; side += 2) {
            struct v3 out = scale(axis[i], (float)side * size[i]), at = add(middle, out);
            build_face(b, sub(sub(at, u), w), sub(add(at, u), w), add(add(at, u), w), add(sub(at, u), w), out, colour, glow);
        }
    }
}

void build_turned(struct build *b, struct v3 at, const struct ring *rings, int count, int sides) {
    for (int i = 0; i + 1 < count; i++) {
        const struct ring *low = &rings[i], *high = &rings[i + 1];
        float along = high->high - low->high, out = low->radius - high->radius, length = sqrtf(along * along + out * out);
        if (length < 1e-6f) continue;
        uint32_t first = (uint32_t)b->corner_count;
        for (int j = 0; j <= sides; j++) {
            float angle = FULL_TURN * (float)j / (float)sides, c = cosf(angle), s = sinf(angle);
            struct v3 normal = V3(c * along / length, out / length, s * along / length);
            build_corner(b, add(at, V3(c * low->radius, low->high, s * low->radius)), normal, low->colour, low->glow);
            build_corner(b, add(at, V3(c * high->radius, high->high, s * high->radius)), normal, high->colour, high->glow);
        }
        if (b->failed) return;
        for (uint32_t j = 0; j < (uint32_t)sides; j++) {
            uint32_t k = first + 2 * j;
            if (low->radius > 0) build_triangle(b, k, k + 1, k + 2);
            if (high->radius > 0) build_triangle(b, k + 1, k + 3, k + 2);
        }
    }
}

void build_blob(struct build *b, struct v3 middle, struct v3 radius, float rough, int seed, struct v3 colour, int sides) {
    int first = b->corner_count, first_index = b->index_count, rows = sides / 2;
    for (int i = 0; i <= rows; i++) {
        float down = FULL_TURN / 2 * (float)i / (float)rows, y = cosf(down), wide = i == 0 || i == rows ? 0 : sinf(down);
        for (int j = 0; j <= sides; j++) {
            float angle = FULL_TURN * (float)(j % sides) / (float)sides;
            struct v3 out = V3(wide * cosf(angle), y, wide * sinf(angle));
            float size = 1 + rough * 2 * (build_noise(out.x * 1.7f + 9, out.y * 1.7f + 9, out.z * 1.7f + 9, seed) - 0.5f);
            float shade = 0.72f + 0.38f * (y * 0.5f + 0.5f);        /* darker below */
            build_corner(b, add(middle, V3(out.x * radius.x * size, out.y * radius.y * size, out.z * radius.z * size)), out,
                         scale(colour, shade), 0);
        }
    }
    if (b->failed) return;
    for (int i = 0; i < rows; i++) {
        for (int j = 0; j < sides; j++) {
            uint32_t k = (uint32_t)(first + i * (sides + 1) + j), below = k + (uint32_t)sides + 1;
            if (i > 0) build_triangle(b, k, k + 1, below + 1);
            if (i < rows - 1) build_triangle(b, k, below + 1, below);
        }
    }
    build_smooth(b, first, first_index);
}

void build_smooth(struct build *b, int first, int first_index) {
    if (b->failed) return;
    struct v3 *sums = calloc((size_t)(b->corner_count - first), sizeof(*sums));
    if (sums == NULL) {
        b->failed = true;
        return;
    }
    for (int i = first_index; i < b->index_count; i += 3) {
        const uint32_t *k = &b->indices[i];
        struct v3 p = b->corners[k[0]].at;
        struct v3 out = cross(sub(b->corners[k[1]].at, p), sub(b->corners[k[2]].at, p));
        for (int j = 0; j < 3; j++) sums[(int)k[j] - first] = add(sums[(int)k[j] - first], out);
    }
    for (int i = first; i < b->corner_count; i++) {
        if (dot(sums[i - first], sums[i - first]) > 0) b->corners[i].normal = unit(sums[i - first]);
    }
    free(sums);
}

/* The corners that those triangles use, and only those. */
static bool take(const struct build *b, int first, int count, uint32_t *renamed, struct mesh *m) {
    m->indices = malloc((size_t)count * 3 * sizeof(uint32_t));
    m->corners = malloc((size_t)(count * 3 < b->corner_count ? count * 3 : b->corner_count) * sizeof(struct corner));
    if (!m->indices || !m->corners) return false;
    memset(renamed, 0, (size_t)b->corner_count * sizeof(uint32_t));
    struct v3 low = V3(1e9f, 1e9f, 1e9f), high = V3(-1e9f, -1e9f, -1e9f);
    for (int i = 0; i < 3 * count; i++) {
        uint32_t k = b->indices[3 * first + i];
        if (renamed[k] == 0) {
            struct v3 p = b->corners[k].at;
            low = V3(smaller(low.x, p.x), smaller(low.y, p.y), smaller(low.z, p.z));
            high = V3(larger(high.x, p.x), larger(high.y, p.y), larger(high.z, p.z));
            m->corners[m->corner_count++] = b->corners[k];
            renamed[k] = (uint32_t)m->corner_count;
        }
        m->indices[i] = renamed[k] - 1;
    }
    struct corner *fitting = realloc(m->corners, (size_t)m->corner_count * sizeof(struct corner));   /* far fewer than there could be */
    if (fitting) m->corners = fitting;
    m->triangle_count = count;
    m->middle = scale(add(low, high), 0.5f);
    for (int i = 0; i < m->corner_count; i++) {
        struct v3 to = sub(m->corners[i].at, m->middle);
        m->radius = larger(m->radius, sqrtf(dot(to, to)));
    }
    return true;
}

int build_done(struct build *b, struct mesh *to, int room, int most) {
    int triangles = b->index_count / 3, pieces = (triangles + most - 1) / most;
    uint32_t *renamed = b->failed ? NULL : malloc(((size_t)b->corner_count + 1) * sizeof(uint32_t));
    if (pieces > room || renamed == NULL) pieces = 0;
    for (int i = 0; i < pieces; i++) {
        int first = (int)((int64_t)triangles * i / pieces), next = (int)((int64_t)triangles * (i + 1) / pieces);
        memset(&to[i], 0, sizeof(to[i]));
        if (take(b, first, next - first, renamed, &to[i])) continue;
        for (int j = 0; j <= i; j++) {
            free(to[j].corners);
            free(to[j].indices);
        }
        pieces = 0;
    }
    free(renamed);
    free(b->corners);
    free(b->indices);
    memset(b, 0, sizeof(*b));
    return pieces;
}

/* ---- Noise ------------------------------------------------------------------------------- */

static float point(int x, int y, int z, int seed) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)z * 2147483647u + (uint32_t)seed * 2246822519u;
    h = (h ^ h >> 13) * 1274126177u;
    h = (h ^ h >> 15) * 2654435761u;
    return (float)((h ^ h >> 16) & 0xFFFFFF) / (float)0xFFFFFF;
}

float build_noise(float x, float y, float z, int seed) {
    float fx = floorf(x), fy = floorf(y), fz = floorf(z);
    int i = (int)fx, j = (int)fy, k = (int)fz;
    float s = smooth(0, 1, x - fx), t = smooth(0, 1, y - fy), u = smooth(0, 1, z - fz), two[2];
    for (int n = 0; n < 2; n++) {
        two[n] = mix(mix(point(i, j, k + n, seed), point(i + 1, j, k + n, seed), s),
                     mix(point(i, j + 1, k + n, seed), point(i + 1, j + 1, k + n, seed), s), t);
    }
    return mix(two[0], two[1], u);
}

float build_rough_noise(float x, float y, float z, int seed) {
    float sum = 0, strength = 0.5f;
    for (int i = 0; i < 4; i++) {
        sum += strength * build_noise(x, y, z, seed + i);
        x *= 2.03f;
        y *= 2.03f;
        z *= 2.03f;
        strength *= 0.5f;
    }
    return sum / 0.9375f;
}
