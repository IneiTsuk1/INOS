#include "intel_3d.h"
#include "unit.h"
#include "string.h"

/* See intel_3d.h. The commands and tables are as in Intel's manual (Open Source PRM, Bay Trail, volume 2),
   the shaders' instructions as in volume 4, part 3. Only what the driver uses is here: all else is wrong. */

int engine_wrong, engine_drawings, engine_sends;
bool engine_sloppy;

#define WRONG(...) do { \
    if (engine_wrong++ < 10) { printf("  3D engine: " __VA_ARGS__); printf("\n"); } \
} while (0)

int printf(const char *format, ...);
float floorf(float), sqrtf(float);

typedef union { uint32_t u; float f; } word;
static float real(uint32_t bits) { return (word){ .u = bits }.f; }
static uint32_t bits_of(float f) { return (word){ .f = f }.u; }

/* ---- What was set up ---- */

static struct {
    bool ready_3d, based;
    uint32_t surface_base, dynamic_base, code_base;
    uint32_t blend, constants, constant_length, sampler, kernel_8, kernel_16, table, corners, corners_end;
    uint32_t width, height;                 /* the drawing rectangle */
    uint32_t seen[8];                       /* a bit for each command that has to come before a drawing */
    int stalls;                             /* PIPE_CONTROLs since the last one that waits */
} set;

/* Which surfaces are in a cache: drawn on and not written back, or read and not forgotten. */
static struct { uint32_t at; bool drawn, read, stale; } cached[16];

static int cache_of(uint32_t at) {
    int empty = -1;
    for (int i = 0; i < 16; i++) {
        if (cached[i].at == at) return i;
        if (cached[i].at == 0) empty = i;
    }
    if (empty < 0) {
        WRONG("too many surfaces");
        empty = 0;
    }
    cached[empty].at = at;
    return empty;
}

/* Page table entries that it has used, until it is told to forget them. */
#define PAGES 0x40000
static uint32_t *remembered[PAGES];

static uint32_t *at(uint32_t address, bool write) {
    uint32_t page = address / 4096;
    uint32_t *now = page < PAGES ? card_memory(address & ~4095u, write) : NULL;
    if (now == NULL) {
        WRONG("no memory at 0x%x", address);
        return NULL;
    }
    if (remembered[page] == NULL) remembered[page] = now;
    if (remembered[page] != now) WRONG("0x%x has moved, and it was not told", address);
    return now + address % 4096 / 4;
}
static uint32_t get(uint32_t address) {
    uint32_t *p = at(address, false);
    return p ? *p : 0;
}

void engine_reset(void) {
    memset(&set, 0, sizeof(set));
    memset(cached, 0, sizeof(cached));
    memset(remembered, 0, sizeof(remembered));
}

/* ---- Surfaces ---- */

struct surface { uint32_t at, pitch, width, height; };

static struct surface surface(int which) {
    uint32_t where = get(set.surface_base + set.table + (uint32_t)which * 4), d[8];
    if (where % 32) WRONG("a surface's table at 0x%x", where);
    for (uint32_t i = 0; i < 8; i++) d[i] = get(set.surface_base + where + i * 4);
    struct surface s = { d[1], (d[3] & 0x3FFFF) + 1, (d[2] & 0x3FFF) + 1, (d[2] >> 16 & 0x3FFF) + 1 };
    if (d[0] >> 29 != 1 || (d[0] >> 18 & 0x1FF) != 192 || (d[0] & 0x3FFF) || d[3] >> 21 || d[4] || d[6] || d[7]) WRONG("a surface like 0x%x", d[0]);
    if (s.pitch % 64 || s.pitch < s.width * 4 || s.at % 4096) WRONG("a surface's rows: %u bytes, %u pixels", s.pitch, s.width);
    return s;
}

static float unit(uint32_t byte) { return (float)(byte & 255) / 255; }

static void texel(const struct surface *s, int x, int y, float *to) {   /* red, green, blue, alpha */
    x = x < 0 ? 0 : x >= (int)s->width ? (int)s->width - 1 : x;
    y = y < 0 ? 0 : y >= (int)s->height ? (int)s->height - 1 : y;
    uint32_t p = get(s->at + (uint32_t)y * s->pitch + (uint32_t)x * 4);
    to[0] = unit(p >> 16); to[1] = unit(p >> 8); to[2] = unit(p); to[3] = unit(p >> 24);
}

static void sample(const struct surface *s, bool linear, float u, float v, float *to) {
    if (!linear) {
        texel(s, (int)floorf(u), (int)floorf(v), to);
        return;
    }
    u = floorf((u - 0.5f) * 256 + 0.5f) / 256;          /* the card has 8 bits for the part of a pixel */
    v = floorf((v - 0.5f) * 256 + 0.5f) / 256;
    float x = floorf(u), y = floorf(v), corner[4][4];
    for (int i = 0; i < 4; i++) texel(s, (int)x + i % 2, (int)y + i / 2, corner[i]);
    for (int i = 0; i < 4; i++) {
        float top = corner[0][i] + (corner[1][i] - corner[0][i]) * (u - x), low = corner[2][i] + (corner[3][i] - corner[2][i]) * (u - x);
        to[i] = top + (low - top) * (v - y);
    }
}

/* ---- Shaders ---- */

static word grf[128][8];
static const struct surface *texture;
static bool linear;

/* A register's number and the place in it, in words from the beginning of all. */
static float source(uint32_t d, uint32_t file, uint32_t type, uint32_t other, int i, uint32_t *raw) {
    word w;
    if (file == 3) {                                    /* the number is in the instruction */
        w.u = other;
        if (type == 5 && other) WRONG("a vector 0x%x", other);
        if (type != 7 && type != 5 && raw == NULL) WRONG("a number of type %u", type);
    } else {
        static const int strides[] = { 0, 1, 2, 4, 8, 16, 32 };
        int across = 1 << (d >> 18 & 7), h = strides[d >> 16 & 3], v = strides[d >> 21 & 7 ? (d >> 21 & 7) : 0];
        int place = (int)(d >> 5 & 255) * 8 + (int)(d & 31) / 4 + i / across * v + i % across * h;
        if (file != 1 || (d >> 15 & 1) || place >= 1024) {
            WRONG("a source 0x%x", d);
            place = 0;
        }
        w = grf[place / 8][place % 8];
        if (type != 7) {
            if (raw == NULL) WRONG("a source of type %u", type);
        } else {
            if (d >> 13 & 1) w.u &= 0x7FFFFFFF;
            if (d >> 14 & 1) w.u ^= 0x80000000;
        }
    }
    if (raw) *raw = w.u;
    return w.f;
}

static float three(const uint32_t *c, int shift, int negative, int i) {
    uint64_t low = c[2] | (uint64_t)c[3] << 32;
    uint32_t d = (uint32_t)(low >> shift);              /* rep, 8 of swizzle, 3 of subregister, 8 of register */
    int place = (int)(d >> 12 & 255) * 8 + (int)(d >> 9 & 7) + (d & 1 ? 0 : i);
    if (!(d & 1) && (d >> 1 & 255) != 0xE4) WRONG("a swizzle 0x%x", d);
    float f = place < 1024 ? grf[place / 8][place % 8].f : 0;
    return c[1] >> negative & 1 ? -f : f;
}

static void run(uint32_t kernel, int width, float (*out)[4]) {
    for (uint32_t pc = set.code_base + kernel;; pc += 16) {
        uint32_t c[4];
        for (uint32_t i = 0; i < 4; i++) c[i] = get(pc + i * 4);
        uint32_t op = c[0] & 127, change = c[0] >> 24 & 15;
        int n = 1 << (c[0] >> 21 & 7);
        if (c[0] >> 16 & 0x1F || c[0] >> 28 & 7 || n > width) {
            WRONG("an instruction 0x%x at 0x%x", c[0], pc);
            return;
        }
        if (op == 0x31 || op == 0x32) {
            int from = (int)(c[2] >> 5 & 255), to = (int)(c[1] >> 21 & 255), regs = width / 8;
            uint32_t what = c[3];
            engine_sends++;
            if (op == 0x31) {
                int in = (int)(what >> 25 & 15), back = (int)(what >> 20 & 31);
                if (change != 2 || (what & 0xFFF) != 1 || (what >> 12 & 31) != 2 || (int)(what >> 17 & 3) != regs || in != 3 * regs ||
                    back != 4 * regs || what >> 31) WRONG("a message 0x%x to the sampler", what);
                float result[16][4];
                for (int i = 0; i < width; i++) {
                    if (grf[from + i / 8][i % 8].f != 0) WRONG("a smaller version of a picture");
                    sample(texture, linear, grf[from + regs + i / 8][i % 8].f, grf[from + 2 * regs + i / 8][i % 8].f, result[i]);
                }
                for (int i = 0; i < width; i++) {
                    for (int k = 0; k < 4; k++) grf[to + k * regs + i / 8][i % 8].f = result[i][k];
                }
                continue;
            }
            /* The last one: the colours of all pixels. */
            if (change != 5 || what != (width == 8 ? 0x88031400 : 0x90031000)) WRONG("a message 0x%x to the target", what);
            for (int i = 0; i < width; i++) {
                for (int k = 0; k < 4; k++) out[i][k] = grf[from + k * regs + i / 8][i % 8].f;
            }
            return;
        }
        word result[16];
        bool triple = op == 0x5B || op == 0x5C;
        if (triple != (c[0] >> 8 & 1)) WRONG("an instruction 0x%x at 0x%x", c[0], pc);
        uint32_t file0 = c[1] >> 5 & 3, type0 = c[1] >> 7 & 7, file1 = c[1] >> 10 & 3, type1 = c[1] >> 12 & 7, type = c[1] >> 2 & 7;
        for (int i = 0; i < n; i++) {
            float a = 0, b = 0;
            uint32_t raw = 0;
            if (triple) {
                a = three(c, 0, 5, i);
                b = three(c, 21, 7, i);
                float d = three(c, 42, 9, i);
                result[i].f = op == 0x5B ? a + b * d : a * b + (1 - a) * d;
                continue;
            }
            if (op != 0x5A) a = source(c[2], file0, type0, c[3], i, op == 0x01 ? &raw : NULL);
            if (op == 0x40 || op == 0x41 || op == 0x02) b = source(c[3], file1, type1, c[3], i, NULL);
            switch (op) {
            case 0x01: result[i].u = raw; if ((type == 7) != (type0 == 7 || type0 == 5)) WRONG("a move to another type"); break;
            case 0x02: result[i].f = change == 4 ? (a >= b ? a : b) : change == 5 ? (a < b ? a : b) : 0;
                       if (change != 4 && change != 5) WRONG("a choice %u", change);
                       break;
            case 0x40: result[i].f = a + b; break;
            case 0x41: result[i].f = a * b; break;
            case 0x38: result[i].f = change == 1 ? 1 / a : change == 4 ? sqrtf(a) : 0;
                       if (change != 1 && change != 4) WRONG("a function %u", change);
                       break;
            case 0x5A: {                                /* p, q, -, r: p * across + q * down + r */
                const word *plane = &grf[c[2] >> 5 & 255][(c[2] & 31) / 4];
                int where = (int)(c[3] >> 5 & 255) + i / 8 * 2;
                result[i].f = plane[0].f * grf[where][i % 8].f + plane[1].f * grf[where + 1][i % 8].f + plane[3].f;
                break;
            }
            default: WRONG("an instruction 0x%x at 0x%x", c[0], pc); return;
            }
        }
        for (int i = 0; i < n; i++) {
            if (c[0] >> 31) result[i].f = result[i].f > 0 ? result[i].f < 1 ? result[i].f : 1 : 0;
            int place = triple ? (int)(c[1] >> 24) * 8 + i
                               : (int)(c[1] >> 21 & 255) * 8 + (int)(c[1] >> 16 & 31) / 4 + i;
            if (place < 1024) grf[place / 8][place % 8] = result[i];
            else WRONG("a register %d", place / 8);
        }
    }
}

/* ---- Drawing ---- */

static uint32_t byte(float f) { return (uint32_t)((f > 0 ? f < 1 ? f : 1 : 0) * 255 + 0.5f); }

static void put(const struct surface *s, uint32_t x, uint32_t y, float *c) {
    uint32_t *p = at(s->at + y * s->pitch + x * 4, true), blend = get(set.dynamic_base + set.blend);
    if (p == NULL) return;
    for (int i = 0; i < 4; i++) c[i] = c[i] > 0 ? c[i] < 1 ? c[i] : 1 : 0;
    if (blend) {
        if (blend != 0xC0198073) WRONG("a way to mix 0x%x", blend);
        float a = c[3], old[4] = { unit(*p >> 16), unit(*p >> 8), unit(*p), unit(*p >> 24) };
        for (int i = 0; i < 3; i++) c[i] = c[i] * a + old[i] * (1 - a);
        c[3] = a + old[3] * (1 - a);
    }
    *p = byte(c[3]) << 24 | byte(c[0]) << 16 | byte(c[1]) << 8 | byte(c[2]);
    if (engine_sloppy && x == 20 && y == 20) *p ^= 0x40;
}

static void draw(void) {
    if (!set.ready_3d || !set.based) WRONG("a drawing before it is set up");
    static const uint8_t needed[] = { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A,
                                      0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2F, 0x30, 0x31, 0x32, 0x33 };
    for (unsigned i = 0; i < sizeof(needed); i++) {
        uint32_t n = needed[i];
        if (n == 0x0F) continue;                        /* scissors: not on */
        if (!(set.seen[n / 32] >> n % 32 & 1)) WRONG("a drawing without command 0x78%02x", n);
    }
    engine_drawings++;
    struct surface target = surface(0), from = surface(1);
    int drawn = cache_of(target.at), read = cache_of(from.at);
    if (cached[read].drawn) WRONG("it reads 0x%x, which is not written back yet", from.at);
    if (cached[read].stale) WRONG("it reads 0x%x, and still has the old one", from.at);
    if (drawn == read) WRONG("it reads what it draws on");
    cached[drawn].drawn = true;
    if (cached[drawn].read) cached[drawn].stale = true;
    cached[read].read = true;
    if (set.width != target.width || set.height != target.height) WRONG("a drawing rectangle of %u x %u", set.width, set.height);
    uint32_t s[4];
    for (uint32_t i = 0; i < 4; i++) s[i] = get(set.dynamic_base + set.sampler + i * 4);
    linear = s[0] == 0x24000;
    if ((s[0] && !linear) || s[1] || s[3] != (linear ? 0x7E492u : 0x492u)) WRONG("a sampler 0x%x 0x%x", s[0], s[3]);
    texture = &from;

    float v[3][4];                                      /* bottom right, bottom left, top left */
    for (uint32_t i = 0; i < 12; i++) v[i / 4][i % 4] = real(get(set.corners + i * 4));
    if (set.corners_end != set.corners + 47) WRONG("corners up to 0x%x", set.corners_end);
    if (v[1][0] != v[2][0] || v[0][1] != v[1][1] || v[0][0] <= v[2][0] || v[0][1] <= v[2][1]) WRONG("corners that are no rectangle");
    int x0 = (int)v[2][0], y0 = (int)v[2][1], x1 = (int)v[0][0], y1 = (int)v[0][1];
    if (x0 < 0 || y0 < 0 || x1 > (int)target.width || y1 > (int)target.height) {
        WRONG("a rectangle from %d, %d to %d, %d", x0, y0, x1, y1);
        return;
    }
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1;) {
            int width = x1 - x >= 16 ? 16 : 8, regs = width / 8, start = regs == 1 ? 4 : 6;
            for (int i = 0; i < 128; i++) for (int k = 0; k < 8; k++) grf[i][k].u = 0x7FC00000;     /* not a number: nobody set it */
            for (int i = 0; i < width; i++) {
                float px = (float)(x + i) + 0.5f, py = (float)y + 0.5f;
                float down = (v[0][1] - py) / (v[0][1] - v[2][1]), across = (v[0][0] - px) / (v[0][0] - v[2][0]) - down;
                grf[2 + i / 8 * 2][i % 8].f = across;
                grf[3 + i / 8 * 2][i % 8].f = down;
            }
            for (uint32_t i = 0; i < set.constant_length * 8; i++) grf[start + (int)i / 8][i % 8].u = get(set.constants + i * 4);
            word *plane = grf[start + (int)set.constant_length];
            for (int k = 0; k < 2; k++) {
                plane[k * 4].f = v[1][2 + k] - v[0][2 + k];
                plane[k * 4 + 1].f = v[2][2 + k] - v[0][2 + k];
                plane[k * 4 + 3].f = v[0][2 + k];
            }
            float out[16][4];
            memset(out, 0, sizeof(out));
            run(width == 16 ? set.kernel_16 : set.kernel_8, width, out);
            for (int i = 0; i < width && x + i < x1; i++) {
                if (out[i][0] != out[i][0] || out[i][3] != out[i][3]) WRONG("a colour that is no number at %d, %d", x + i, y);
                put(&target, (uint32_t)(x + i), (uint32_t)y, out[i]);
            }
            x += width;
        }
    }
}

/* ---- Commands ---- */

static void pipe(const uint32_t *c) {
    uint32_t what = c[1];
    bool waits = what >> 20 & 1;
    if (what & ~0x115FCBFu) WRONG("PIPE_CONTROL 0x%x", what);
    /* The manual: a wait needs one of these with it; and at most 3 in a row without a wait. */
    if (waits && !(what & (1u << 0 | 1u << 1 | 1u << 5 | 1u << 12 | 1u << 13 | 1u << 14))) WRONG("PIPE_CONTROL 0x%x only waits", what);
    set.stalls = waits ? 0 : set.stalls + 1;
    if (set.stalls > 3) WRONG("a fourth PIPE_CONTROL that does not wait");
    if (what & 1u << 12) for (int i = 0; i < 16; i++) cached[i].drawn = false;
    if (what & 1u << 10) {
        for (int i = 0; i < 16; i++) {
            if (cached[i].drawn) WRONG("it forgets pictures before 0x%x is written back", cached[i].at);
            cached[i].read = cached[i].stale = false;
            cached[i].at = 0;
        }
    }
    if (what & 1u << 18) {
        if (!waits || !(what & 1u << 14)) WRONG("it does not forget addresses with 0x%x", what);
        memset(remembered, 0, sizeof(remembered));
    }
    if (what & 1u << 14) {
        if (!(what & 1u << 24) || c[2] % 8) WRONG("a number to 0x%x", c[2]);
        uint32_t *p = at(c[2], true);
        if (p) { p[0] = c[3]; p[1] = c[4]; }
    } else if (c[2] || c[3]) {
        WRONG("PIPE_CONTROL 0x%x with a number", what);
    }
}

static bool zeros(const uint32_t *c, uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to; i++) if (c[i]) return false;
    return true;
}

/* The station is off, or as it was on the real driver's list. */
#define SAME(...) do { \
    static const uint32_t must_[] = { __VA_ARGS__ }; \
    if (memcmp(c + 1, must_, sizeof(must_)) || !zeros(c, 1 + sizeof(must_) / 4, n)) WRONG("command 0x%x with 0x%x", c[0], c[1]); \
} while (0)

uint32_t engine_command(uint32_t start, uint32_t head, uint32_t size) {
    uint32_t c[40] = { get(start + head) };
    if (c[0] == 0) return 1;
    uint32_t kind = c[0] >> 16, n = kind == 0x6904 || kind == 0x680B ? 1 : (c[0] & 0xFF) + 2;
    if (n > 40 || head + n * 4 > size) {
        WRONG("command 0x%x at 0x%x", c[0], head);
        return 0;
    }
    for (uint32_t i = 1; i < n; i++) c[i] = get(start + head + i * 4);
    if (kind >> 8 == 0x78) set.seen[(kind & 255) / 32] |= 1u << (kind & 255) % 32;
    switch (kind) {
    case 0x7A00: if (n != 5) WRONG("PIPE_CONTROL of %u words", n); pipe(c); break;
    case 0x6904: set.ready_3d = (c[0] & 3) == 0; break;
    case 0x6102: SAME(0); break;
    case 0x1100:
        if (n != 3 || (c[1] != 0xB010 && c[1] != 0xB020 && c[1] != 0xB024 && c[1] != 0x20C0)) WRONG("register 0x%x", c[1]);
        break;
    case 0x790A: case 0x7906: SAME(0); break;
    case 0x7912: case 0x7913: case 0x7914: case 0x7915: case 0x7916: if (n != 2) WRONG("command 0x%x", c[0]); break;
    case 0x6101:
        set.surface_base = c[2] & ~4095u;
        set.dynamic_base = c[3] & ~4095u;
        set.code_base = c[5] & ~4095u;
        for (int i = 1; i < 10; i++) if (!(c[i] & 1)) WRONG("a base address that does not count");
        set.based = true;
        break;
    case 0x7809: SAME(0x02850000, 0x22220000, 0x02850000, 0x11230000, 0x02850008, 0x11230000); break;
    case 0x680B: break;
    case 0x7830: SAME(0x04000200); break;
    case 0x7831: case 0x7832: case 0x7833: SAME(0x04000000); break;
    case 0x780E: case 0x7825: if (!(c[1] & 1) || get(set.dynamic_base + (c[1] & ~63u)) || c[1] % 64 != 1) WRONG("a table 0x%x", c[1]); break;
    case 0x7823: if (c[1] % 32 || get(set.dynamic_base + c[1]) || get(set.dynamic_base + c[1] + 4) != bits_of(1)) WRONG("a depth range"); break;
    case 0x7815: case 0x7816: case 0x7819: case 0x781A: SAME(0, 0, 1); break;
    case 0x790D: SAME(0, 0x88); break;
    case 0x7818: SAME(1); break;
    case 0x7810: case 0x781B: case 0x781C: case 0x781D: case 0x781E: case 0x7811: case 0x7813:
    case 0x7826: case 0x7827: case 0x7828: case 0x7829: case 0x7806: case 0x7807: case 0x7804: SAME(0); break;
    case 0x7812: SAME(0, 0x200); break;
    case 0x781F: SAME(0x00400810); break;
    case 0x7814: SAME(0x20000800); break;
    case 0x7805: SAME(0xE0040000, 0, 0, 1); break;
    case 0x7900: set.width = (c[2] & 0xFFFF) + 1; set.height = (c[2] >> 16) + 1; if (n != 4 || c[1] || c[3]) WRONG("a drawing rectangle"); break;
    case 0x7824: set.blend = c[1] & ~63u; if (c[1] % 64 != 1 || get(set.dynamic_base + set.blend + 4) != 0xB) WRONG("a way to mix"); break;
    case 0x7817:
        set.constant_length = c[1];
        set.constants = c[3] & ~31u;
        if (n != 7 || c[1] < 1 || c[1] > 3 || c[3] % 32 != 1 || c[2] || c[4] || c[5] || c[6]) WRONG("constants");
        break;
    case 0x782F: set.sampler = c[1]; if (c[1] % 32) WRONG("a sampler at 0x%x", c[1]); break;
    case 0x7820:
        set.kernel_8 = c[1];
        set.kernel_16 = c[7];
        if (n != 8 || c[1] % 64 || c[7] % 64 || c[2] != 0x08080000 || c[3] || c[4] != 0x2F000C03 || c[5] != 0x00040006 || c[6] != c[1]) WRONG("a shader");
        break;
    case 0x782A: set.table = c[1]; if (c[1] % 32 || c[1] > 0xFFFF) WRONG("a table of surfaces at 0x%x", c[1]); break;
    case 0x7808:
        set.corners = c[2];
        set.corners_end = c[3];
        if (n != 5 || c[1] != 0x14010 || c[4]) WRONG("corners");
        break;
    case 0x7B00:
        if (n != 7) WRONG("a drawing");
        if (zeros(c, 2, 7) && c[1] == 1) break;         /* of nothing */
        if (c[1] != 15 || c[2] != 3 || c[3] || c[4] != 1 || c[5] || c[6]) WRONG("a drawing 0x%x", c[1]);
        draw();
        break;
    default:
        WRONG("command 0x%x at 0x%x", c[0], head);
        return 0;
    }
    return n;
}
