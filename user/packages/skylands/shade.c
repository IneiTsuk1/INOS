#include "shade.h"
#include <stddef.h>

/* ---- Noise: a picture of random hills, which repeats without a seam -------------------- */

#define SIDE 256                        /* a power of two */
static struct { float height, slope_x, slope_y, spare; } hills[SIDE][SIDE] __attribute__((aligned(16)));

static float random_at(uint32_t x, uint32_t y, uint32_t seed) {
    uint32_t h = x * 374761393u + y * 668265263u + seed * 2246822519u;
    h = (h ^ h >> 13) * 1274126177u;
    h ^= h >> 16;
    return (float)(h & 0xFFFFFF) / (float)0xFFFFFF;
}

void shade_begin(void) {
    static bool made;
    if (made) return;
    made = true;
    float strength = 0.5f;
    for (uint32_t cells = 8, seed = 1; cells <= 128; cells *= 2, seed++, strength *= 0.5f) {
        for (uint32_t y = 0; y < SIDE; y++) {
            for (uint32_t x = 0; x < SIDE; x++) {
                float at_x = (float)(x * cells) / SIDE, at_y = (float)(y * cells) / SIDE;
                uint32_t i = (uint32_t)at_x, j = (uint32_t)at_y, right = (i + 1) % cells, down = (j + 1) % cells;
                float s = smooth(0, 1, at_x - (float)i), t = smooth(0, 1, at_y - (float)j);
                hills[y][x].height += strength * mix(mix(random_at(i, j, seed), random_at(right, j, seed), s),
                                                     mix(random_at(i, down, seed), random_at(right, down, seed), s), t);
            }
        }
    }
    for (int y = 0; y < SIDE; y++) {
        for (int x = 0; x < SIDE; x++) {
            hills[y][x].slope_x = 16 * (hills[y][(x + 1) % SIDE].height - hills[y][(x + SIDE - 1) % SIDE].height);
            hills[y][x].slope_y = 16 * (hills[(y + 1) % SIDE][x].height - hills[(y + SIDE - 1) % SIDE][x].height);
        }
    }
}

/* The hills at four places, mixed from the four points around each: x is the height, from 0 to 1 and
   mostly near a half, and y and z are the slopes. One hill of the largest is 32 across. */
static struct f43 hills_at(f4 x, f4 y) {
    x = between4(x, -1e6f, 1e6f);
    y = between4(y, -1e6f, 1e6f);
    i4 column = floor4(x), row = floor4(y);
    f4 s = x - float4(column), t = y - float4(row);
    __m128 lane[4];
    for (int i = 0; i < 4; i++) {
        int x0 = column[i] & (SIDE - 1), y0 = row[i] & (SIDE - 1), x1 = (x0 + 1) & (SIDE - 1), y1 = (y0 + 1) & (SIDE - 1);
        f4 a = (f4)_mm_load_ps(&hills[y0][x0].height), b = (f4)_mm_load_ps(&hills[y0][x1].height);
        f4 c = (f4)_mm_load_ps(&hills[y1][x0].height), d = (f4)_mm_load_ps(&hills[y1][x1].height);
        f4 across = all(s[i]);
        lane[i] = (__m128)mix4(mix4(a, b, across), mix4(c, d, across), all(t[i]));
    }
    _MM_TRANSPOSE4_PS(lane[0], lane[1], lane[2], lane[3]);
    return (struct f43){ (f4)lane[0], (f4)lane[1], (f4)lane[2] };
}

/* ---- The sky ------------------------------------------------------------------------------- */

static f4 power8(f4 x) { x *= x; x *= x; return x * x; }

/* Without clouds: what the sea and the haze show. */
static struct f43 plain_sky(const struct view *v, struct f43 look) {
    f4 up = most4(look.y, all(0)), low = all(1) - up;
    f4 toward = most4(dot43(look, all3(v->sun)), all(0)), near = power8(toward);
    struct f43 sky = mix43(all3(v->zenith), all3(v->horizon), low * low * low * low);
    return add43(sky, scale43(all3(v->glare), (all(0.22f) * near + all(0.5f) * power8(near)) * (all(0.35f) + low * all(0.65f))));
}

/* Curtains of light: thin sheets stand upright, high up, and we look through them from
   below. A sheet is where the noise is close to a half, and each step is one height. */
static struct f43 aurora(const struct view *v, int steps, struct f43 look, f4 over) {
    struct f43 sum = { all(0), all(0), all(0) };
    float drift = v->seconds * 0.35f;
    for (int i = 0; i < steps; i++) {
        float high = ((float)i + 0.5f) / (float)steps;
        f4 far = all(6.5f + 4.0f * high) * over;
        f4 x = look.x * far, z = look.z * far;
        f4 bend = hills_at(x * all(0.8f) + all(drift), z * all(0.8f) - all(drift * 0.6f)).x;
        f4 sheet = hills_at(x * all(1.9f) + bend * all(26) + all(drift), z * all(0.8f) + bend * all(9)).x - all(0.5f);
        f4 thin = most4(all(1) - sheet * sheet * all(190), all(0));
        thin *= thin;
        float bright = high < 0.12f ? high / 0.12f : (1 - high) * 1.1f;
        struct v3 colour = mix3(V3(0.06f, 0.95f, 0.50f), V3(0.55f, 0.16f, 0.85f), smooth(0.25f, 0.95f, high));
        sum = add43(sum, scale43(all3(scale(colour, bright)), thin));
    }
    return scale43(sum, all(2.3f / (float)steps));
}

static f4 stars(const struct view *v, struct f43 look, f4 over) {
    f4 x = look.x * over * all(170) + all(v->seconds * 0.02f), z = look.z * over * all(170);
    i4 column = floor4(x), row = floor4(z);
    f4 dx = x - float4(column) - all(0.5f), dz = z - float4(row) - all(0.5f), shine;
    for (int i = 0; i < 4; i++) {
        float chance = random_at((uint32_t)column[i], (uint32_t)row[i], 77);
        shine[i] = chance > 0.985f ? (chance - 0.985f) * 66 : 0;
    }
    return shine * most4(all(1) - (dx * dx + dz * dz) * all(7), all(0));
}

static struct f43 sky(const struct view *v, const struct quality *q, struct f43 look) {
    struct f43 light = plain_sky(v, look);
    f4 up = most4(look.y, all(0.02f)), over = all(1) / (up + all(0.09f));
    f4 above = between4(look.y * all(9), 0, 1);             /* nothing of this at the horizon */
    if (v->night > 0) {
        light = add43(light, scale43(all3(V3(0.9f, 0.95f, 1.1f)), stars(v, look, over) * all(v->night) * above));
        if (q->aurora_steps) light = add43(light, scale43(aurora(v, q->aurora_steps, look, over), all(v->night) * above));
    }
    /* The sun: a disc, and only above the horizon. */
    f4 toward = dot43(look, all3(v->sun));
    f4 disc = between4((toward - all(0.99955f)) * all(5000), 0, 1);
    light = add43(light, scale43(all3(v->glare), disc * all(14)));
    /* Clouds, on a ceiling. */
    f4 x = look.x * over * all(13) + all(v->seconds * 0.30f), z = look.z * over * all(13) + all(v->seconds * 0.12f);
    struct f43 cloud = hills_at(x, z);
    f4 thick = cloud.x;
    if (q->cloud_layers > 1) thick += (hills_at(x * all(3.1f) + all(40), z * all(3.1f)).x - all(0.5f)) * all(0.38f);
    if (q->cloud_layers > 2) thick += (hills_at(x * all(8.7f), z * all(8.7f) + all(90)).x - all(0.5f)) * all(0.16f);
    f4 cover = between4((thick - all(0.52f + 0.13f * v->night)) * all(5), 0, 1) * above;
    cover = cover * cover * (all(3) - cover - cover) * all(0.9f);
    struct v3 around = add(scale(v->zenith, 0.7f), scale(v->horizon, 0.5f));
    f4 lit = between4(all(0.75f) - (thick - all(0.52f)) * all(1.5f) + (cloud.y * all(v->light.x) + cloud.z * all(v->light.z)) * all(-0.35f), 0.15f, 1.1f);
    lit += most4(toward, all(0)) * most4(toward, all(0)) * (all(1) - cover) * all(0.8f);
    return mix43(light, add43(all3(around), scale43(all3(scale(v->light_colour, 0.34f)), lit)), cover);
}

/* What is far away takes the colour of the sky behind it. */
static struct f43 haze(const struct view *v, struct f43 light, struct f43 look, f4 distance) {
    f4 x = distance * all(0.0016f);
    f4 clear = all(1) / (all(1) + x + x * x * all(0.7f));
    struct f43 level = { look.x, all(0.03f), look.z };
    return mix43(plain_sky(v, level), light, clear);
}

static struct f43 sea(const struct view *v, struct f43 look) {
    f4 down = most4(-look.y, all(0.0015f)), distance = all(v->eye.y - v->sea) / down;
    f4 x = all(v->eye.x) + look.x * distance, z = all(v->eye.z) + look.z * distance;
    f4 calm = all(1) / (all(1) + distance * all(0.006f));   /* far waves are too small to see */
    float t = v->seconds;
    struct f43 big = hills_at(x * all(0.35f) + all(t * 0.8f), z * all(0.35f) + all(t * 0.5f));
    struct f43 small = hills_at(x * all(1.7f) - all(t * 1.9f), z * all(1.7f) + all(t * 1.3f));
    f4 slope_x = (big.y + small.y * all(0.7f)) * calm * all(0.16f), slope_z = (big.z + small.z * all(0.7f)) * calm * all(0.16f);
    struct f43 normal = unit43((struct f43){ -slope_x, all(1), -slope_z });
    f4 facing = dot43(look, normal);
    struct f43 mirror = add43(look, scale43(normal, all(-2) * facing));
    mirror.y = most4(mirror.y, all(0.01f));
    f4 flat = between4(all(1) + facing, 0, 1), flat2 = flat * flat;
    f4 shine = all(0.03f) + all(0.97f) * flat2 * flat2 * flat;
    struct v3 deep = add(scale(v->light_colour, 0.018f), scale(v->zenith, 0.10f));
    deep = V3(deep.x * 0.35f, deep.y * 1.1f, deep.z * 1.2f);
    struct f43 light = mix43(all3(deep), plain_sky(v, mirror), shine);
    f4 glint = most4(dot43(mirror, all3(v->light)), all(0));
    glint = power8(power8(glint));
    light = add43(light, scale43(all3(v->light_colour), glint * all(1.6f)));
    return haze(v, light, look, distance);
}

struct f43 shade_nothing(const struct view *v, const struct quality *q, struct f43 look) {
    i4 below = (i4)(look.y < all(0));
    int which = bits4(below);
    if (which == 0) return sky(v, q, look);
    if (which == 15) return sea(v, look);
    return choose43(below, sea(v, look), sky(v, q, look));
}

/* ---- Surfaces ---------------------------------------------------------------------------------- */

/* How much of the sun's light arrives: 0 to 1, from the four points of the picture around each place. */
static f4 sunlit(const struct view *v, const struct shadow_map *s, struct f43 at, struct f43 normal) {
    float half = (float)s->size * 0.5f, over = half / v->reach, texel = 2 * v->reach / (float)s->size;
    /* A little off the surface, or it would be in its own shadow. */
    struct f43 from = add43(add43(at, scale43(normal, all(1.6f * texel))), all3(scale(v->middle, -1)));
    f4 x = dot43(from, all3(s->right)) * all(over) + all(half - 0.5f);
    f4 y = all(half - 0.5f) - dot43(from, all3(s->up)) * all(over);
    f4 near = dot43(from, all3(v->light)) * all(0.5f / v->reach) + all(0.5f + 0.6f * texel / v->reach);
    x = between4(x, 0, (float)s->size - 1.001f);
    y = between4(y, 0, (float)s->size - 1.001f);
    i4 column = whole4(x), row = whole4(y);
    f4 a, b, c, d;
    for (int i = 0; i < 4; i++) {
        const float *p = &s->near[row[i] * s->size + column[i]];
        a[i] = p[0];
        b[i] = p[1];
        c[i] = p[s->size];
        d[i] = p[s->size + 1];
    }
    f4 one = all(1), none = all(0), across = x - float4(column);
    a = choose4((i4)(a > near), none, one);
    b = choose4((i4)(b > near), none, one);
    c = choose4((i4)(c > near), none, one);
    d = choose4((i4)(d > near), none, one);
    return mix4(mix4(a, b, across), mix4(c, d, across), y - float4(row));
}

struct f43 shade_surface(const struct view *v, const struct quality *q, const struct shadow_map *s,
                         struct f43 at, struct f43 normal, struct f43 colour, f4 glow, struct f43 look, f4 distance) {
    normal = unit43(normal);
    struct f43 smooth_normal = normal;
    if (q->relief) {
        /* The noise lies on the ground, and is slanted so that walls have it too. */
        struct f43 bump = hills_at((at.x + at.y * all(0.61f)) * all(5.3f), (at.z + at.y * all(0.83f)) * all(5.3f));
        f4 seen = all(1) / (all(1) + distance * distance * all(0.0006f)) * between4(all(1) - glow, 0, 1);
        f4 strong = seen * all(0.22f);
        normal = unit43((struct f43){ normal.x - bump.y * strong, normal.y - (bump.y + bump.z) * strong * all(0.35f), normal.z - bump.z * strong });
        colour = scale43(colour, all(1) + (bump.x - all(0.5f)) * all(1.1f) * seen);
    }
    f4 sun = most4(dot43(normal, all3(v->light)), all(0));
    if (s && bits4((i4)(sun > all(0)))) sun *= sunlit(v, s, at, smooth_normal);
    f4 up = normal.y * all(0.5f) + all(0.5f);
    struct v3 above = add(scale(v->zenith, 0.75f), scale(v->horizon, 0.45f));
    above = add(above, scale(V3(0.035f, 0.10f, 0.095f), v->night));
    struct v3 below = add(scale(v->horizon, 0.16f), scale(v->light_colour, 0.03f));
    struct f43 light = add43(mix43(all3(below), all3(above), up), scale43(all3(v->light_colour), sun));
    /* The rim that light from behind gives. */
    f4 edge = between4(all(1) + dot43(look, normal), 0, 1);
    light = add43(light, scale43(all3(v->horizon), edge * edge * edge * all(0.25f)));
    light = (struct f43){ light.x * colour.x, light.y * colour.y, light.z * colour.z };
    light = add43(light, scale43(colour, glow * all(0.35f + 1.25f * v->night)));
    return haze(v, light, look, distance);
}

struct f43 shade_expose(struct f43 light) {
    f4 *part[3] = { &light.x, &light.y, &light.z };
    for (int i = 0; i < 3; i++) {
        f4 x = *part[i] * all(0.85f);
        x = x * (x * all(2.51f) + all(0.03f)) / (x * (x * all(2.43f) + all(0.59f)) + all(0.14f));      /* as film does it */
        *part[i] = root4(between4(x, 0, 1)) * all(255);
    }
    return light;
}
