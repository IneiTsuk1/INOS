/* A small TrueType renderer: see font.h. The file may be damaged, or made
   to harm us: every read of it goes through u8, u16 and u32, which check
   that they stay inside, and every size taken from it has a limit. */
#include "font.h"
#include "libc.h"
#include "sys/mman.h"
#include "utf8.h"

#define MAX_SIZE   200              /* pixels */
#define MAX_POINTS 4000             /* in one glyph, all its parts together */
#define MAX_PARTS  64
#define MAX_DEPTH  4                /* parts made of parts */
#define PHASES     4                /* a glyph starts at a quarter of a pixel */
#define BUCKETS    256
#define MAX_CACHED 3000             /* then forget them all, and start again */
#define TAB        4                /* spaces */

/* ---- The file ------------------------------------------------------------------------ */

static const uint8_t *file;
static size_t file_size;
static bool looked;                 /* for FONT_FILE */
static struct {
    uint32_t cmap, glyf, loca, hmtx, kern;          /* where the tables start; 0: none */
    uint32_t glyf_size, map, map_format, kern_pairs;
    int glyphs, wide_metrics, long_loca;
    int units, ascent, descent, x_height;           /* in font units, `units` to the size */
} font;

static uint32_t u8(uint64_t at) { return at < file_size ? file[at] : 0; }
static uint32_t u16(uint64_t at) { return u8(at) << 8 | u8(at + 1); }
static int s16(uint64_t at) { return (int16_t)u16(at); }
static uint32_t u32(uint64_t at) { return u16(at) << 16 | u16(at + 2); }

static uint32_t find_table(const char *tag, uint32_t *size) {
    uint32_t count = u16(4);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t at = 12 + 16 * i, start = u32(at + 8), length = u32(at + 12);
        if (at + 16 > file_size) break;
        if (memcmp(file + at, tag, 4) != 0) continue;
        if (start >= file_size || length > file_size - start) return 0;
        if (size) *size = length;
        return start;
    }
    return 0;
}

/* The table that turns characters into glyphs: all of Unicode (format 12),
   or its first 65536 characters (format 4). */
static void find_map(void) {
    uint32_t count = u16(font.cmap + 2);
    for (uint32_t i = 0; i < count && i < 32; i++) {
        uint32_t at = font.cmap + 4 + 8 * i, platform = u16(at), kind = u16(at + 2);
        uint64_t map = (uint64_t)font.cmap + u32(at + 4);
        uint32_t format = u16(map);
        bool unicode = platform == 0 || (platform == 3 && (kind == 1 || kind == 10));
        if (!unicode || map >= file_size || (format != 4 && format != 12) || format <= font.map_format) continue;
        font.map = (uint32_t)map;
        font.map_format = format;
    }
}

static void find_kerning(void) {
    uint32_t kern = find_table("kern", NULL);
    if (kern == 0 || u16(kern) != 0 || u16(kern + 2) == 0) return;
    uint32_t coverage = u16(kern + 8);
    if ((coverage >> 8) != 0 || (coverage & 1) == 0) return;       /* format 0, side by side */
    font.kern = kern + 18;
    font.kern_pairs = u16(kern + 10);
}

static bool open_font(void) {
    memset(&font, 0, sizeof(font));
    uint32_t kind = u32(0);
    if (kind != 0x00010000 && kind != 0x74727565) return false;     /* "true" */
    uint32_t head = find_table("head", NULL), hhea = find_table("hhea", NULL), maxp = find_table("maxp", NULL);
    uint32_t os2_size = 0, os2 = find_table("OS/2", &os2_size);
    font.cmap = find_table("cmap", NULL);
    font.glyf = find_table("glyf", &font.glyf_size);
    font.loca = find_table("loca", NULL);
    font.hmtx = find_table("hmtx", NULL);
    if (!head || !hhea || !maxp || !font.cmap || !font.glyf || !font.loca || !font.hmtx) return false;
    font.units = (int)u16(head + 18);
    font.long_loca = s16(head + 50);
    font.ascent = s16(hhea + 4);
    font.descent = -s16(hhea + 6);
    font.wide_metrics = (int)u16(hhea + 34);
    font.glyphs = (int)u16(maxp + 4);
    if (os2 && os2_size >= 88 && u16(os2) >= 2) font.x_height = s16(os2 + 86);
    find_map();
    find_kerning();
    return font.units >= 16 && font.units <= 16384 && font.glyphs > 0 && font.wide_metrics > 0 && font.map &&
           font.ascent > 0 && font.descent >= 0 && font.ascent <= 4 * font.units && font.descent <= 4 * font.units;
}

static int glyph_of(int character) {
    uint32_t c = (uint32_t)character, map = font.map;
    if (font.map_format == 12) {
        uint32_t low = 0, high = u32(map + 12);
        if (high > file_size / 12) high = (uint32_t)(file_size / 12);
        while (low < high) {
            uint32_t mid = (low + high) / 2;
            uint64_t group = (uint64_t)map + 16 + 12 * (uint64_t)mid;
            if (c > u32(group + 4)) low = mid + 1;
            else if (c < u32(group)) high = mid;
            else return (int)((u32(group + 8) + c - u32(group)) & 0xFFFF);
        }
        return 0;
    }
    if (c > 0xFFFF) return 0;
    uint32_t twice = u16(map + 6) & ~1u, low = 0, high = twice / 2;
    while (low < high) {
        uint32_t mid = (low + high) / 2;
        if (c > u16(map + 14 + 2 * mid)) low = mid + 1;
        else high = mid;
    }
    if (low >= twice / 2) return 0;
    uint64_t starts = (uint64_t)map + 16 + twice, at = starts + 2 * low;
    uint32_t start = u16(at), delta = u16(at + twice), offset = u16(at + 2 * twice);
    if (c < start) return 0;
    if (offset == 0) return (int)((c + delta) & 0xFFFF);
    uint32_t glyph = u16(at + 2 * twice + offset + 2 * (c - start));
    return glyph ? (int)((glyph + delta) & 0xFFFF) : 0;
}

static int advance_of(int glyph) {
    if (glyph >= font.wide_metrics) glyph = font.wide_metrics - 1;
    return (int)u16(font.hmtx + 4 * (uint64_t)glyph);
}

/* How much closer (or further) these two are than their widths say. */
static int kerning(int left, int right) {
    uint32_t pair = (uint32_t)left << 16 | (uint32_t)right, low = 0, high = font.kern_pairs;
    while (low < high) {
        uint32_t mid = (low + high) / 2;
        uint64_t at = font.kern + 6 * (uint64_t)mid;
        uint32_t here = u32(at);
        if (here == pair) return s16(at + 4);
        if (here < pair) low = mid + 1;
        else high = mid;
    }
    return 0;
}

/* ---- A glyph's outline ------------------------------------------------------------------ */

/* Points of closed curves. Those not on the curve pull it towards them
   (quadratic Bezier curves). */
struct point { float x, y; bool on, last; };
static struct point points[MAX_POINTS];
static int point_count, part_count;

/* x' = a x + c y + e, y' = b x + d y + f. */
struct transform { float a, b, c, d, e, f; };

static void add_simple(uint64_t at, uint64_t end, int contours, const struct transform *t) {
    uint64_t ends = at + 10;
    int count = (int)u16(ends + 2 * (uint64_t)(contours - 1)) + 1, first = point_count;
    if (count > MAX_POINTS - point_count) return;
    uint64_t p = ends + 2 * (uint64_t)contours;
    p += 2 + u16(p);                                /* skip the hinting program */
    static uint8_t flags[MAX_POINTS];
    for (int i = 0; i < count; ) {
        if (p >= end) return;
        uint8_t flag = (uint8_t)u8(p++);
        int times = flag & 8 ? (int)u8(p++) + 1 : 1;
        while (times-- > 0 && i < count) flags[i++] = flag;
    }
    static int xs[MAX_POINTS];
    for (int axis = 0, value = 0; axis < 2; axis++, value = 0) {
        uint8_t is_short = axis ? 4 : 2, same = axis ? 32 : 16;
        for (int i = 0; i < count; i++) {
            if (flags[i] & is_short) {
                int step = (int)u8(p++);
                value += flags[i] & same ? step : -step;
            } else if (!(flags[i] & same)) {
                value += s16(p);
                p += 2;
            }
            if (axis == 0) {
                xs[i] = value;
            } else {
                float x = (float)xs[i], y = (float)value;
                points[first + i] = (struct point){ t->a * x + t->c * y + t->e, t->b * x + t->d * y + t->f,
                                                    flags[i] & 1, false };
            }
        }
    }
    for (int i = 0; i < contours; i++) {
        int last = (int)u16(ends + 2 * (uint64_t)i);
        if (last < count) points[first + last].last = true;
    }
    points[first + count - 1].last = true;
    point_count += count;
}

static float f2dot14(uint64_t at) {
    return (float)s16(at) / 16384.0f;
}

static void add_glyph(int glyph, const struct transform *t, int depth) {
    if (glyph < 0 || glyph >= font.glyphs || depth > MAX_DEPTH || ++part_count > MAX_PARTS) return;
    uint64_t entry = font.loca + (uint64_t)glyph * (font.long_loca ? 4 : 2);
    uint32_t from = font.long_loca ? u32(entry) : 2 * u16(entry);
    uint32_t to = font.long_loca ? u32(entry + 4) : 2 * u16(entry + 2);
    if (from >= to || to > font.glyf_size) return;          /* nothing to draw: a space */
    uint64_t at = (uint64_t)font.glyf + from, end = (uint64_t)font.glyf + to;
    int contours = s16(at);
    if (contours > 0) add_simple(at, end, contours, t);
    if (contours >= 0) return;
    at += 10;
    for (bool more = true; more && at < end; ) {            /* made of others, such as é of e and ´ */
        uint32_t flags = u16(at);
        int part = (int)u16(at + 2);
        struct transform p = { 1, 0, 0, 1, 0, 0 };
        at += 4;
        float dx = flags & 1 ? (float)s16(at) : (float)(int8_t)u8(at);
        float dy = flags & 1 ? (float)s16(at + 2) : (float)(int8_t)u8(at + 1);
        at += flags & 1 ? 4 : 2;
        if (flags & 2) { p.e = dx; p.f = dy; }              /* else: points to line up, which is rare */
        if (flags & 8) { p.a = p.d = f2dot14(at); at += 2; }
        else if (flags & 0x40) { p.a = f2dot14(at); p.d = f2dot14(at + 2); at += 4; }
        else if (flags & 0x80) {
            p.a = f2dot14(at); p.b = f2dot14(at + 2); p.c = f2dot14(at + 4); p.d = f2dot14(at + 6);
            at += 8;
        }
        struct transform both = {
            t->a * p.a + t->c * p.b, t->b * p.a + t->d * p.b, t->a * p.c + t->c * p.d, t->b * p.c + t->d * p.d,
            t->a * p.e + t->c * p.f + t->e, t->b * p.e + t->d * p.f + t->f };
        add_glyph(part, &both, depth + 1);
        more = flags & 0x20;
    }
}

/* ---- From outline to pixels ---------------------------------------------------------------- */

/* Each edge adds, in every row, how much of each pixel lies to its right.
   Adding those up along the row gives how much of each pixel is inside:
   exact soft edges, with no trying of several points for each pixel. */
struct raster { float *cells; int width, height, stride; };

static void add_line(struct raster *r, float x0, float y0, float x1, float y1) {
    if (y0 == y1) return;
    float way = 1;
    if (y0 > y1) {
        float x = x0, y = y0;
        x0 = x1; y0 = y1; x1 = x; y1 = y;
        way = -1;
    }
    float slope = (x1 - x0) / (y1 - y0), x = x0;
    for (int row = (int)y0; row < r->height && (float)row < y1; row++) {
        float *cells = r->cells + (size_t)row * (size_t)r->stride;
        float top = y0 > (float)row ? y0 : (float)row, low = y1 < (float)(row + 1) ? y1 : (float)(row + 1);
        float next = x + slope * (low - top), d = way * (low - top);
        float left = x < next ? x : next, right = x < next ? next : x;
        /* Rounding may put them a hair outside. */
        if (left < 0) left = 0;
        if (right > (float)r->width) right = (float)r->width;
        if (left > right) left = right;
        int first = (int)left, last = (int)right;
        if (first == last) {                    /* within one pixel */
            float inside = d * (1 - ((left + right) / 2 - (float)first));
            cells[first] += inside;
            cells[first + 1] += d - inside;
        } else {
            float per = d / (right - left);
            for (int i = first; i <= last; i++) {
                float a = i == first ? left : (float)i, b = i == last ? right : (float)(i + 1);
                float part = per * (b - a), inside = part * ((float)(i + 1) - (a + b) / 2);
                cells[i] += inside;
                cells[i + 1] += part - inside;
            }
        }
        x = next;
    }
}

static void add_curve(struct raster *r, struct point a, struct point control, struct point b) {
    float bend = fabsf(a.x - 2 * control.x + b.x) + fabsf(a.y - 2 * control.y + b.y);
    int steps = 1 + (int)sqrtf(bend * 2);       /* straight pieces no further off than one can see */
    if (steps > 32) steps = 32;
    float x = a.x, y = a.y;
    for (int i = 1; i <= steps; i++) {
        float t = (float)i / (float)steps, u = 1 - t;
        float nx = u * u * a.x + 2 * u * t * control.x + t * t * b.x;
        float ny = u * u * a.y + 2 * u * t * control.y + t * t * b.y;
        add_line(r, x, y, nx, ny);
        x = nx;
        y = ny;
    }
}

static struct point middle(struct point a, struct point b) {
    return (struct point){ (a.x + b.x) / 2, (a.y + b.y) / 2, true, false };
}

/* One closed curve: points[first] to points[last]. */
static void add_contour(struct raster *r, int first, int last) {
    int count = last - first + 1;
    struct point start = points[first];
    if (!start.on) start = points[last].on ? points[last] : middle(points[first], points[last]);
    struct point here = start, control = { 0 };
    bool have_control = false;
    for (int i = 0; i < count; i++) {
        struct point p = points[first + i];
        if (p.on) {
            if (have_control) add_curve(r, here, control, p);
            else add_line(r, here.x, here.y, p.x, p.y);
            here = p;
            have_control = false;
        } else {
            if (have_control) {                 /* between two of these there is a point on the curve */
                struct point between = middle(control, p);
                add_curve(r, here, control, between);
                here = between;
            }
            control = p;
            have_control = true;
        }
    }
    if (have_control) add_curve(r, here, control, start);
    else add_line(r, here.x, here.y, start.x, start.y);
}

/* ---- The glyphs drawn so far ------------------------------------------------------------------ */

struct glyph {
    struct glyph *next;
    int index, size, phase;
    int left, top, width, height;   /* from the pen, on the baseline, to its picture */
    uint8_t cover[];                /* 0 to 255: how much of each pixel is ink */
};
static struct glyph *cache[BUCKETS];
static int cached;

static void forget_glyphs(void) {
    for (int i = 0; i < BUCKETS; i++) {
        for (struct glyph *g = cache[i], *next; g; g = next) {
            next = g->next;
            free(g);
        }
        cache[i] = NULL;
    }
    cached = 0;
}

static float scale_of(int size) {
    return (float)size / (float)font.units;
}

/* Up and down, small letters get a whole number of pixels: their tops are
   then sharp, which matters most for reading. */
static float scale_up_of(int size) {
    float scale = scale_of(size), high = (float)font.x_height * scale;
    if (high < 3 || high > 30) return scale;
    return scale * (float)(int)(high + 0.5f) / high;
}

static struct glyph *render(int index, int size, int phase) {
    struct transform t = { scale_of(size), 0, 0, -scale_up_of(size), (float)phase / PHASES, 0 };
    point_count = part_count = 0;
    add_glyph(index, &t, 0);
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (int i = 0; i < point_count; i++) {
        const struct point *p = &points[i];
        if (i == 0 || p->x < x0) x0 = p->x;
        if (i == 0 || p->x > x1) x1 = p->x;
        if (i == 0 || p->y < y0) y0 = p->y;
        if (i == 0 || p->y > y1) y1 = p->y;
    }
    /* Nothing sensible is many times larger than its size. */
    float most = 8 * (float)size;
    if (!(x0 > -most && y0 > -most && x1 < most && y1 < most)) point_count = 0;
    int left = 0, top = 0, width = 0, height = 0;
    if (point_count > 0) {
        left = (int)floorf(x0);
        top = (int)floorf(y0);
        width = (int)ceilf(x1) - left;
        height = (int)ceilf(y1) - top;
    }
    struct glyph *g = malloc(sizeof(*g) + (size_t)width * (size_t)height);
    if (g == NULL) return NULL;
    *g = (struct glyph){ NULL, index, size, phase, left, top, width, height };
    if (width == 0 || height == 0) return g;
    struct raster r = { NULL, width, height, width + 2 };
    r.cells = calloc((size_t)r.stride * (size_t)height, sizeof(float));
    if (r.cells == NULL) {
        free(g);
        return NULL;
    }
    for (int i = 0; i < point_count; i++) {
        points[i].x -= (float)left;
        points[i].y -= (float)top;
    }
    for (int i = 0, first = 0; i < point_count; i++) {
        if (!points[i].last) continue;
        add_contour(&r, first, i);
        first = i + 1;
    }
    for (int y = 0; y < height; y++) {
        float sum = 0;
        for (int x = 0; x < width; x++) {
            sum += r.cells[y * r.stride + x];
            float ink = fabsf(sum);
            g->cover[y * width + x] = ink >= 1 ? 255 : (uint8_t)(ink * 255 + 0.5f);
        }
    }
    free(r.cells);
    return g;
}

static const struct glyph *get_glyph(int index, int size, int phase) {
    unsigned bucket = ((unsigned)index * 31 + (unsigned)size * 7 + (unsigned)phase) % BUCKETS;
    for (struct glyph *g = cache[bucket]; g; g = g->next) {
        if (g->index == index && g->size == size && g->phase == phase) return g;
    }
    if (cached >= MAX_CACHED) forget_glyphs();
    struct glyph *g = render(index, size, phase);
    if (g == NULL) return NULL;
    g->next = cache[bucket];
    cache[bucket] = g;
    cached++;
    return g;
}

/* ---- Text -------------------------------------------------------------------------------------- */

static bool have_font(void) {
    if (looked) return file != NULL;
    looked = true;
    int fd = open(FONT_FILE, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0) return false;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 12) {
        void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p != MAP_FAILED) {
            file = p;
            file_size = (size_t)st.st_size;
            if (!open_font()) {
                munmap(p, file_size);
                file = NULL;
            }
        }
    }
    close(fd);
    return file != NULL;
}

bool font_use(const uint8_t *data, size_t length) {
    forget_glyphs();
    looked = data != NULL;
    file = data;                                /* FONT_FILE's mapping stays: once is little */
    file_size = data ? length : 0;
    if (data == NULL) return have_font();
    if (open_font()) return true;
    file = NULL;
    return false;
}

static int sane(int size) {
    return size < 4 ? 4 : size > MAX_SIZE ? MAX_SIZE : size;
}

static int old_scale(int size) {                /* for the 8x16 font */
    return size < 32 ? 1 : size / 16;
}

int font_height(int size) {
    size = sane(size);
    if (!have_font()) return CANVAS_TEXT_H * old_scale(size);
    float up = scale_up_of(size);
    return (int)ceilf((float)font.ascent * up) + (int)ceilf((float)font.descent * up);
}

/* Go through the text up to `end`, drawing it if there is a canvas. The
   width, in pixels and parts of one. */
static float walk(struct canvas *c, int x, int y, const char *text, const char *end, uint32_t colour, int size) {
    float scale = scale_of(size), pen = 0;
    int baseline = y + (int)ceilf((float)font.ascent * scale_up_of(size)), before = -1;
    while (text < end) {
        int character = utf8_next(&text);
        if (character == 0) break;
        int times = character == '\t' ? TAB : 1;
        if (character < ' ') character = ' ';
        int index = glyph_of(character);
        if (before >= 0 && font.kern_pairs) pen += (float)kerning(before, index) * scale;
        before = index;
        if (c && character != ' ') {
            int quarters = (int)floorf(pen * PHASES + 0.5f);
            int whole = quarters >= 0 ? quarters / PHASES : -((PHASES - 1 - quarters) / PHASES);
            const struct glyph *g = get_glyph(index, size, quarters - whole * PHASES);
            if (g) canvas_cover(c, x + whole + g->left, baseline + g->top, g->width, g->height, g->cover, colour);
        }
        pen += (float)(times * advance_of(index)) * scale;
        if (c && (float)x + pen > (float)c->width + (float)size) break;     /* the rest is off the edge */
    }
    return pen;
}

/* The width of a character in the 8x16 font. */
static int old_width(int character, int size) {
    return CANVAS_TEXT_W * old_scale(size) * (character == '\t' ? TAB : 1);
}

int font_width_of(const char *text, size_t n, int size) {
    size = sane(size);
    if (have_font()) return (int)ceilf(walk(NULL, 0, 0, text, text + n, 0, size));
    int width = 0;
    for (const char *end = text + n; text < end && *text; ) width += old_width(utf8_next(&text), size);
    return width;
}

int font_width(const char *text, int size) {
    return font_width_of(text, strlen(text), size);
}

void font_draw_part(struct canvas *c, int x, int y, const char *text, size_t n, uint32_t colour, int size) {
    size = sane(size);
    if (have_font()) {
        walk(c, x, y, text, text + n, colour, size);
        return;
    }
    for (const char *end = text + n; text < end && *text && x < c->width; ) {
        char one[5] = { 0 };
        int character = utf8_next(&text);
        if (character > ' ') utf8_put(one, character);
        canvas_text(c, x, y, one, colour, old_scale(size));
        x += old_width(character, size);
    }
}

void font_draw(struct canvas *c, int x, int y, const char *text, uint32_t colour, int size) {
    font_draw_part(c, x, y, text, strlen(text), colour, size);
}

/* Go through the text until `x` pixels: the byte position there. Between
   two characters, the nearer end of the one at `x`, or (`whole`) its
   start. */
static size_t find(const char *text, size_t n, float x, bool whole, int size) {
    float scale = file ? scale_of(size) : 0, pen = 0;
    const char *at = text;
    int before = -1;
    while (at < text + n && *at) {
        const char *next = at;
        int character = utf8_next(&next);
        float width;
        if (file) {
            int index = glyph_of(character < ' ' ? ' ' : character);
            if (before >= 0 && font.kern_pairs) pen += (float)kerning(before, index) * scale;
            before = index;
            width = (float)(advance_of(index) * (character == '\t' ? TAB : 1)) * scale;
        } else {
            width = (float)old_width(character, size);
        }
        if (whole ? pen + width > x : pen + width / 2 > x) break;
        pen += width;
        at = next;
    }
    return (size_t)(at - text);
}

size_t font_fit(const char *text, size_t n, int width, int size) {
    have_font();
    return find(text, n, (float)width, true, sane(size));
}

size_t font_position_in(const char *text, size_t n, int x, int size) {
    have_font();
    return find(text, n, (float)x, false, sane(size));
}

size_t font_position(const char *text, int x, int size) {
    return font_position_in(text, strlen(text), x, size);
}

void font_draw_in(struct canvas *c, int x, int y, int width, const char *text, uint32_t colour, int size) {
    static const char dots[] = "\xE2\x80\xA6";
    size_t length = strlen(text);
    if (width <= 0) return;
    if (font_width_of(text, length, size) <= width) {
        font_draw_part(c, x, y, text, length, colour, size);
        return;
    }
    int room = width - font_width(dots, size);
    if (room < 0) return;
    size_t n = font_fit(text, length, room, size);
    font_draw_part(c, x, y, text, n, colour, size);
    font_draw(c, x + font_width_of(text, n, size), y, dots, colour, size);
}
