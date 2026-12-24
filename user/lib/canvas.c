#include "canvas.h"
#include "libc.h"
#include "utf8.h"
#include "../../src/font8x16.h"
#include "../../src/font8x16_more.h"

static bool clip(const struct canvas *c, int *x, int *y, int *w, int *h) {
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > c->width)  *w = c->width - *x;
    if (*y + *h > c->height) *h = c->height - *y;
    return *w > 0 && *h > 0;
}

static uint32_t *at(const struct canvas *c, int x, int y) {
    return c->pixels + (size_t)y * (size_t)c->pitch + x;
}

static uint32_t solid;              /* 0, or the alpha of a solid pixel if we keep it */

void canvas_keep_alpha(void) {
    solid = 0xFF000000;
}

void canvas_fill(struct canvas *c, int x, int y, int w, int h, uint32_t colour) {
    if (!clip(c, &x, &y, &w, &h)) return;
    colour |= solid;
    for (int row = y; row < y + h; row++) {
        uint32_t *p = at(c, x, row);
        for (int i = 0; i < w; i++) p[i] = colour;
    }
}

void canvas_clear(struct canvas *c, int x, int y, int w, int h) {
    if (!clip(c, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) memset(at(c, x, row), 0, (size_t)w * 4);
}

/* `alpha` parts of `over` and 255 - alpha of `under`, rounded. */
static uint32_t mix(uint32_t over, uint32_t under, uint32_t alpha) {
    return (over * alpha + under * (255 - alpha) + 127) / 255;
}

/* The same on a pixel that is itself partly clear. */
static uint32_t blend_clear(uint32_t over, uint32_t under, uint32_t alpha) {
    uint32_t below = (under >> 24) * (255 - alpha), all = alpha * 255 + below, result = (all + 127) / 255 << 24;
    for (int shift = 0; shift < 24; shift += 8) {
        result |= ((over >> shift & 0xFF) * alpha * 255 + (under >> shift & 0xFF) * below + all / 2) / all << shift;
    }
    return result;
}

static uint32_t blend(uint32_t over, uint32_t under, uint32_t alpha) {
    if (alpha == 255) return (over & 0xFFFFFF) | solid;
    if (alpha == 0) return under;
    if (solid && under >> 24 != 255) return blend_clear(over, under, alpha);
    return solid | mix(over >> 16 & 0xFF, under >> 16 & 0xFF, alpha) << 16 |
           mix(over >> 8 & 0xFF, under >> 8 & 0xFF, alpha) << 8 |
           mix(over & 0xFF, under & 0xFF, alpha);
}

void canvas_fill_alpha(struct canvas *c, int x, int y, int w, int h, uint32_t colour, int alpha) {
    if (!clip(c, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) {
        uint32_t *p = at(c, x, row);
        for (int i = 0; i < w; i++) p[i] = blend(colour, p[i], (uint32_t)alpha);
    }
}

int canvas_round_cover(int x, int y, int w, int h, int radius) {
    int from_side = x < w - 1 - x ? x : w - 1 - x, from_end = y < h - 1 - y ? y : h - 1 - y;
    if (from_side < 0 || from_end < 0) return 0;
    if (from_side >= radius || from_end >= radius) return 255;
    float dx = (float)(radius - from_side) - 0.5f, dy = (float)(radius - from_end) - 0.5f;
    float inside = (float)radius - sqrtf(dx * dx + dy * dy) + 0.5f;
    return inside <= 0 ? 0 : inside >= 1 ? 255 : (int)(inside * 255);
}

void canvas_round(struct canvas *c, int x, int y, int w, int h, int radius, uint32_t colour, int alpha) {
    int left = x, top = y, width = w, height = h;
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;
    if (!clip(c, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) {
        uint32_t *p = at(c, 0, row);
        int corner = row - top < radius || row - top >= height - radius ? radius : 0;
        for (int col = x; col < x + w; col++) {
            if (col == left + corner || (col == x && col > left + corner)) {    /* between the corners */
                int end = left + width - corner < x + w ? left + width - corner : x + w;
                if (alpha == 255) for (; col < end; col++) p[col] = colour | solid;
                else for (; col < end; col++) p[col] = blend(colour, p[col], (uint32_t)alpha);
                if (col >= x + w) break;
            }
            int cover = canvas_round_cover(col - left, row - top, width, height, radius);
            p[col] = blend(colour, p[col], (uint32_t)(cover * alpha / 255));
        }
    }
}

void canvas_line(struct canvas *c, int x0, int y0, int x1, int y1, uint32_t colour) {
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int error = dx + dy;
    for (;;) {                                  /* Bresenham's line */
        if (x0 >= 0 && y0 >= 0 && x0 < c->width && y0 < c->height) *at(c, x0, y0) = colour | solid;
        if (x0 == x1 && y0 == y1) break;
        int twice = 2 * error;
        if (twice >= dy) { error += dy; x0 += sx; }
        if (twice <= dx) { error += dx; y0 += sy; }
    }
}

/* The 8x16 font's picture of a character, or of '?'. */
static const uint8_t *glyph_of(int character) {
    if (character >= 0 && character < 128) return font8x16[character];
    int low = 0, high = (int)(sizeof(font8x16_more) / sizeof(font8x16_more[0]));
    while (low < high) {
        int mid = (low + high) / 2;
        if (font8x16_more[mid].character == character) return font8x16_more[mid].rows;
        if (font8x16_more[mid].character < character) low = mid + 1;
        else high = mid;
    }
    return font8x16['?'];
}

void canvas_text(struct canvas *c, int x, int y, const char *text, uint32_t colour, int scale) {
    for (int character; (character = utf8_next(&text)) != 0; x += CANVAS_TEXT_W * scale) {
        if (x >= c->width || x + CANVAS_TEXT_W * scale <= 0) continue;
        const uint8_t *glyph = glyph_of(character);
        for (int gy = 0; gy < CANVAS_TEXT_H; gy++) {
            for (int gx = 0; gx < CANVAS_TEXT_W; gx++) {
                if ((glyph[gy] << gx) & 0x80) canvas_fill(c, x + gx * scale, y + gy * scale, scale, scale, colour);
            }
        }
    }
}

int canvas_text_width(const char *text, int scale) {
    return (int)utf8_count(text, strlen(text)) * CANVAS_TEXT_W * scale;
}

void canvas_glyph(struct canvas *c, int x, int y, int character, uint32_t colour, uint32_t behind) {
    if (x < 0 || y < 0 || x + CANVAS_TEXT_W > c->width || y + CANVAS_TEXT_H > c->height) return;
    const uint8_t *glyph = glyph_of(character);
    for (int gy = 0; gy < CANVAS_TEXT_H; gy++) {
        uint32_t *p = at(c, x, y + gy);
        for (int gx = 0; gx < CANVAS_TEXT_W; gx++) p[gx] = (glyph[gy] << gx) & 0x80 ? colour | solid : behind | solid;
    }
}

void canvas_cover(struct canvas *c, int x, int y, int w, int h, const uint8_t *cover, uint32_t colour) {
    int left = x, top = y, stride = w;
    if (!clip(c, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) {
        const uint8_t *from = cover + (size_t)(row - top) * (size_t)stride + (x - left);
        uint32_t *p = at(c, x, row);
        for (int i = 0; i < w; i++) p[i] = blend(colour, p[i], from[i]);
    }
}

struct canvas canvas_part(const struct canvas *c, int x, int y, int w, int h) {
    if (!clip(c, &x, &y, &w, &h)) return (struct canvas){ c->pixels, 0, 0, c->pitch };
    return (struct canvas){ at(c, x, y), w, h, c->pitch };
}

void canvas_blit(struct canvas *to, int x, int y, const struct canvas *from) {
    int left = x, top = y, w = from->width, h = from->height;
    if (!clip(to, &x, &y, &w, &h)) return;
    for (int row = 0; row < h; row++) {
        memcpy(at(to, x, y + row), at(from, x - left, y - top + row), (size_t)w * 4);
    }
}

void canvas_mix(struct canvas *c, const struct canvas *other, int alpha) {
    uint32_t a = (uint32_t)alpha + (alpha > 127), b = 256 - a;
    for (int y = 0; y < c->height; y++) {
        uint32_t *p = c->pixels + (size_t)y * (size_t)c->pitch;
        const uint32_t *q = other->pixels + (size_t)y * (size_t)other->pitch;
        for (int x = 0; x < c->width; x++) {
            p[x] = (((p[x] & 0xFF00FF) * b + (q[x] & 0xFF00FF) * a) >> 8 & 0xFF00FF) |
                   (((p[x] & 0xFF00) * b + (q[x] & 0xFF00) * a) >> 8 & 0xFF00);
        }
    }
}

void canvas_layer(struct canvas *to, int x, int y, const struct canvas *from) {
    int left = x, top = y, w = from->width, h = from->height;
    if (!clip(to, &x, &y, &w, &h)) return;
    for (int row = y; row < y + h; row++) {
        const uint32_t *source = at(from, x - left, row - top);
        uint32_t *p = at(to, x, row);
        for (int i = 0; i < w; i++) if (source[i] >> 24) p[i] = blend(source[i], p[i], source[i] >> 24);
    }
}

void canvas_image(struct canvas *to, int x, int y, int w, int h, const struct canvas *from) {
    if (w <= 0 || h <= 0) return;
    int cx = x, cy = y, cw = w, ch = h;
    if (!clip(to, &cx, &cy, &cw, &ch)) return;
    for (int row = cy; row < cy + ch; row++) {  /* the nearest pixel of the picture */
        const uint32_t *source = at(from, 0, (int)((int64_t)(row - y) * from->height / h));
        uint32_t *p = at(to, 0, row);
        for (int col = cx; col < cx + cw; col++) {
            uint32_t pixel = source[(int64_t)(col - x) * from->width / w];
            p[col] = blend(pixel, p[col], pixel >> 24);
        }
    }
}

/* Between two colours: `part` of 256 of the second. */
static uint32_t between(uint32_t a, uint32_t b, uint32_t part) {
    uint32_t red_blue = ((a & 0xFF00FF) * (256 - part) + (b & 0xFF00FF) * part) >> 8 & 0xFF00FF;
    return red_blue | (((a & 0xFF00) * (256 - part) + (b & 0xFF00) * part) >> 8 & 0xFF00);
}

void canvas_photo(struct canvas *to, int x, int y, int w, int h, const struct canvas *from) {
    int cx = x, cy = y, cw = w, ch = h;
    if (w <= 0 || h <= 0 || !clip(to, &cx, &cy, &cw, &ch)) return;
    for (int row = cy; row < cy + ch; row++) {  /* where it is in the picture, in 256ths of a pixel */
        int64_t down = (int64_t)(row - y) * from->height * 256 / h;
        int y0 = (int)(down >> 8), y1 = y0 + 1 < from->height ? y0 + 1 : y0;
        const uint32_t *upper = at(from, 0, y0), *lower = at(from, 0, y1);
        uint32_t *p = at(to, 0, row);
        for (int col = cx; col < cx + cw; col++) {
            int64_t across = (int64_t)(col - x) * from->width * 256 / w;
            int x0 = (int)(across >> 8), x1 = x0 + 1 < from->width ? x0 + 1 : x0;
            uint32_t part = (uint32_t)across & 255;
            p[col] = between(between(upper[x0], upper[x1], part), between(lower[x0], lower[x1], part), (uint32_t)down & 255);
        }
    }
}

struct canvas canvas_shrink(const struct canvas *from, int width, int height) {
    struct canvas c = { malloc((size_t)width * (size_t)height * 4), width, height, width };
    if (c.pixels == NULL) return (struct canvas){ 0 };
    for (int row = 0; row < height; row++) {
        int y0 = (int)((int64_t)row * from->height / height), y1 = (int)((int64_t)(row + 1) * from->height / height);
        if (y1 == y0) y1++;                     /* it is smaller than that */
        for (int col = 0; col < width; col++) {
            int x0 = (int)((int64_t)col * from->width / width), x1 = (int)((int64_t)(col + 1) * from->width / width);
            uint64_t red = 0, green = 0, blue = 0, alpha = 0, count = 0;
            if (x1 == x0) x1++;
            for (int y = y0; y < y1; y++) {
                const uint32_t *source = from->pixels + (size_t)y * (size_t)from->pitch;
                for (int x = x0; x < x1; x++, count++) {
                    uint32_t p = source[x], a = p >> 24;
                    red += (p >> 16 & 255) * a;
                    green += (p >> 8 & 255) * a;
                    blue += (p & 255) * a;
                    alpha += a;
                }
            }
            c.pixels[(size_t)row * (size_t)width + (size_t)col] =
                alpha == 0 ? 0 : (uint32_t)(alpha / count) << 24 | (uint32_t)(red / alpha) << 16 |
                                 (uint32_t)(green / alpha) << 8 | (uint32_t)(blue / alpha);
        }
    }
    return c;
}

/* ---- .bmp files (as the kernel's bmp.c) ------------------------------------------ */

struct file_header {
    char magic[2];                  /* "BM" */
    uint32_t file_size, reserved;
    uint32_t pixels_at;             /* where the pixel rows start */
} __attribute__((packed));

struct info_header {
    uint32_t size;                  /* 40, or more for newer versions */
    int32_t width;
    int32_t height;                 /* negative: the top row comes first */
    uint16_t planes, bits;
    uint32_t compression;           /* 0: plain; 3: the masks below */
    uint32_t image_size, x_resolution, y_resolution, colours, important;
    uint32_t red_mask, green_mask, blue_mask, alpha_mask;       /* newer headers only */
} __attribute__((packed));

#define BMP_MAX_SIDE 4096
#define BMP_MAX_FILE (96 * 1024 * 1024)

static const char *decode(const uint8_t *file, size_t size, struct canvas *out) {
    const struct file_header *f = (const struct file_header *)file;
    const struct info_header *h = (const struct info_header *)(file + sizeof(*f));
    /* A file can say anything: check every number first. */
    if (size < sizeof(*f) + 40 || f->magic[0] != 'B' || f->magic[1] != 'M') return "not a BMP file";
    if (h->size < 40 || h->size > size - sizeof(*f) || h->planes != 1) return "damaged header";
    if (h->bits != 24 && h->bits != 32) return "only 24- and 32-bit pictures are supported";
    bool has_alpha = false;
    if (h->compression == 3 && h->bits == 32) {
        if (size < sizeof(*f) + 52) return "no colour masks";
        if (h->red_mask != 0x00FF0000 || h->green_mask != 0x0000FF00 || h->blue_mask != 0x000000FF)
            return "unusual colour masks";
        has_alpha = h->size >= 56 && h->alpha_mask == 0xFF000000;
    } else if (h->compression != 0) {
        return "compressed pictures are not supported";
    }
    bool top_down = h->height < 0;
    int64_t width = h->width, height = top_down ? -(int64_t)h->height : h->height;
    if (width <= 0 || height <= 0 || width > BMP_MAX_SIDE || height > BMP_MAX_SIDE) return "bad size";
    size_t pixel_bytes = h->bits / 8, row_bytes = ((size_t)width * pixel_bytes + 3) & ~(size_t)3;
    if (f->pixels_at > size || size - f->pixels_at < row_bytes * (size_t)height) return "file too short";

    uint32_t *pixels = malloc((size_t)(width * height) * 4);
    if (pixels == NULL) return "not enough memory";
    for (int64_t y = 0; y < height; y++) {
        const uint8_t *p = file + f->pixels_at + row_bytes * (size_t)(top_down ? y : height - 1 - y);
        for (int64_t x = 0; x < width; x++, p += pixel_bytes) {
            uint32_t alpha = has_alpha ? p[3] : 255;
            pixels[y * width + x] = alpha << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
        }
    }
    *out = (struct canvas){ pixels, (int)width, (int)height, (int)width };
    return NULL;
}

const char *bmp_load(const char *path, struct canvas *out) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) return strerror(errno);
    struct stat st;
    const char *problem = "cannot read it";
    if (fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= BMP_MAX_FILE) {
        uint8_t *file = malloc((size_t)st.st_size);
        if (file == NULL) problem = "not enough memory";
        else if (fread(file, 1, (size_t)st.st_size, f) == (size_t)st.st_size) problem = decode(file, (size_t)st.st_size, out);
        free(file);
    }
    fclose(f);
    return problem;
}
