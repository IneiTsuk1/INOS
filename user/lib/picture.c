/* PNG files, and choosing what reads a picture. */
#include "libc.h"
#include "inflate.h"
#include "picture.h"

/* ---- PNG (www.w3.org/TR/png) ----------------------------------------------------------- */

enum { GREY = 0, COLOUR = 2, PALETTE = 3, GREY_ALPHA = 4, COLOUR_ALPHA = 6 };

struct png {
    uint32_t width, height;
    int depth, kind, samples;           /* bits in a sample; samples in a pixel */
    bool interlaced;
    uint32_t palette[256];              /* with alpha */
    int colours;
    bool has_clear;                     /* one colour of the picture is clear: */
    uint16_t clear[3];
};

/* The picture comes in 7 parts if it is interlaced: from where, and each how many pixels. */
static const uint8_t passes[7][4] = { { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 }, { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 } };

static uint32_t number(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool is(const uint8_t *chunk, const char *name) {
    return memcmp(chunk + 4, name, 4) == 0;
}

static size_t row_bytes(const struct png *png, uint32_t width) {
    return ((size_t)width * (size_t)(png->samples * png->depth) + 7) / 8;
}

static uint8_t paeth(int left, int up, int corner) {
    int guess = left + up - corner, a = abs(guess - left), b = abs(guess - up), c = abs(guess - corner);
    return (uint8_t)(a <= b && a <= c ? left : b <= c ? up : corner);
}

/* Undo what a row's first byte says was done to it. `up`: the row before,
   or NULL; `back`: bytes to the same sample of the pixel before. */
static bool unfilter(uint8_t *row, const uint8_t *up, size_t bytes, size_t back, int filter) {
    if (filter > 4) return false;
    for (size_t i = 0; i < bytes; i++) {
        int left = i >= back ? row[i - back] : 0, above = up ? up[i] : 0, corner = up && i >= back ? up[i - back] : 0;
        if (filter == 1) row[i] = (uint8_t)(row[i] + left);
        if (filter == 2) row[i] = (uint8_t)(row[i] + above);
        if (filter == 3) row[i] = (uint8_t)(row[i] + (left + above) / 2);
        if (filter == 4) row[i] = (uint8_t)(row[i] + paeth(left, above, corner));
    }
    return true;
}

static uint32_t sample(const struct png *png, const uint8_t *row, size_t at) {
    if (png->depth == 16) return (uint32_t)row[2 * at] << 8 | row[2 * at + 1];
    if (png->depth == 8) return row[at];
    size_t bit = at * (size_t)png->depth;
    return (uint32_t)(row[bit / 8] >> (8 - png->depth - (int)(bit % 8))) & ((1u << png->depth) - 1);
}

static uint32_t pixel_of(const struct png *png, const uint8_t *row, uint32_t x) {
    uint32_t s[4] = { 0 }, most = (1u << png->depth) - 1, alpha = 255;
    for (int i = 0; i < png->samples; i++) s[i] = sample(png, row, (size_t)x * (size_t)png->samples + (size_t)i);
    if (png->kind == PALETTE) return s[0] < (uint32_t)png->colours ? png->palette[s[0]] : 0xFF000000;
    bool colour = png->kind & 2;
    if (png->has_clear && s[0] == png->clear[0] && (!colour || (s[1] == png->clear[1] && s[2] == png->clear[2]))) alpha = 0;
    for (int i = 0; i < png->samples; i++) s[i] = s[i] * 255 / most;
    if (png->kind & 4) alpha = s[png->samples - 1];
    return alpha << 24 | s[0] << 16 | s[colour ? 1 : 0] << 8 | s[colour ? 2 : 0];
}

/* A part of the picture: every `dx`th pixel of every `dy`th row. Moves *raw on. */
static bool read_pass(const struct png *png, uint8_t **raw, const uint8_t pass[4], uint32_t *pixels) {
    uint32_t dx = pass[2], dy = pass[3];
    uint32_t width = (png->width - pass[0] + dx - 1) / dx, height = (png->height - pass[1] + dy - 1) / dy;
    size_t bytes = row_bytes(png, width), back = (size_t)(png->samples * png->depth + 7) / 8;
    const uint8_t *up = NULL;
    if (png->width <= pass[0] || png->height <= pass[1]) return true;
    for (uint32_t y = 0; y < height; y++) {
        uint8_t *row = *raw + 1;
        if (!unfilter(row, up, bytes, back, row[-1])) return false;
        for (uint32_t x = 0; x < width; x++) {
            pixels[(size_t)(pass[1] + y * dy) * png->width + pass[0] + x * dx] = pixel_of(png, row, x);
        }
        up = row;
        *raw += bytes + 1;
    }
    return true;
}

static const char *read_header(const uint8_t *data, size_t length, struct png *png) {
    if (length != 13) return "damaged header";
    *png = (struct png){ .width = number(data), .height = number(data + 4), .depth = data[8], .kind = data[9], .interlaced = data[12] };
    if (png->width == 0 || png->height == 0 || png->width > PICTURE_MAX_SIDE || png->height > PICTURE_MAX_SIDE) return "bad size";
    int d = png->depth;
    bool small = d == 1 || d == 2 || d == 4;
    if (png->kind == GREY) png->samples = small || d == 8 || d == 16 ? 1 : 0;
    if (png->kind == PALETTE) png->samples = small || d == 8 ? 1 : 0;
    if (png->kind == COLOUR) png->samples = d == 8 || d == 16 ? 3 : 0;
    if (png->kind == GREY_ALPHA) png->samples = d == 8 || d == 16 ? 2 : 0;
    if (png->kind == COLOUR_ALPHA) png->samples = d == 8 || d == 16 ? 4 : 0;
    return png->samples == 0 || data[10] || data[11] || data[12] > 1 ? "damaged header" : NULL;
}

/* How many bytes are packed in it. */
static size_t raw_size(const struct png *png) {
    if (!png->interlaced) return (row_bytes(png, png->width) + 1) * png->height;
    size_t size = 0;
    for (int i = 0; i < 7; i++) {
        if (png->width <= passes[i][0] || png->height <= passes[i][1]) continue;
        size += (row_bytes(png, (png->width - passes[i][0] + passes[i][2] - 1) / passes[i][2]) + 1) *
                ((png->height - passes[i][1] + passes[i][3] - 1) / passes[i][3]);
    }
    return size;
}

static const char *unpack(const struct png *png, const uint8_t *packed, size_t length, struct canvas *out) {
    static const uint8_t whole[4] = { 0, 0, 1, 1 };
    size_t size = raw_size(png);
    uint8_t *raw = malloc(size), *at = raw;
    uint32_t *pixels = malloc((size_t)png->width * png->height * 4);
    const char *problem = raw == NULL || pixels == NULL ? "not enough memory" : NULL;
    if (!problem && !zlib_unpack(packed, length, raw, size)) problem = "damaged";
    for (int i = 0; !problem && i < (png->interlaced ? 7 : 1); i++) {
        if (!read_pass(png, &at, png->interlaced ? passes[i] : whole, pixels)) problem = "damaged";
    }
    free(raw);
    if (problem) free(pixels);
    else *out = (struct canvas){ pixels, (int)png->width, (int)png->height, (int)png->width };
    return problem;
}

const char *png_decode(const uint8_t *file, size_t size, struct canvas *out) {
    struct png png = { 0 };
    const char *problem = NULL;
    if (size < 8 || memcmp(file, "\x89PNG\r\n\x1a\n", 8) != 0) return "not a PNG file";
    uint8_t *packed = malloc(size);             /* the parts of the picture, one after the other */
    size_t length = 0;
    if (packed == NULL) return "not enough memory";
    for (size_t at = 8; !problem; ) {
        if (size - at < 12) {                   /* it was cut off */
            problem = "file too short";
            break;
        }
        const uint8_t *chunk = file + at, *data = chunk + 8;
        size_t bytes = number(chunk);
        if (bytes > size - at - 12) problem = "file too short";
        else if (png.samples == 0) problem = is(chunk, "IHDR") ? read_header(data, bytes, &png) : "damaged header";
        else if (is(chunk, "PLTE")) {
            png.colours = bytes / 3 > 256 ? 256 : (int)(bytes / 3);
            for (int i = 0; i < png.colours; i++) png.palette[i] = 0xFF000000 | number(data + 3 * i) >> 8;
        } else if (is(chunk, "tRNS") && png.kind == PALETTE) {
            for (size_t i = 0; i < bytes && i < 256; i++) png.palette[i] = (png.palette[i] & 0xFFFFFF) | (uint32_t)data[i] << 24;
        } else if (is(chunk, "tRNS") && bytes >= (size_t)png.samples * 2 && !(png.kind & 4)) {
            png.has_clear = true;
            for (int i = 0; i < png.samples; i++) png.clear[i] = (uint16_t)(data[2 * i] << 8 | data[2 * i + 1]);
        } else if (is(chunk, "IDAT")) {
            memcpy(packed + length, data, bytes);
            length += bytes;
        } else if (is(chunk, "IEND")) break;
        else if (!(chunk[4] & 32)) problem = "it needs something we do not have";
        at += bytes + 12;
    }
    if (!problem && png.kind == PALETTE && png.colours == 0) problem = "no colours";
    if (!problem) problem = unpack(&png, packed, length, out);
    free(packed);
    return problem;
}

/* ---- Any picture ------------------------------------------------------------------------ */

const char *picture_decode(const uint8_t *file, size_t size, struct canvas *out) {
    if (size >= 2 && memcmp(file, "BM", 2) == 0) return bmp_decode(file, size, out);
    if (size >= 4 && memcmp(file, "\x89PNG", 4) == 0) return png_decode(file, size, out);
    return "not a BMP or PNG picture";
}

const char *picture_load(const char *path, struct canvas *out) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) return strerror(errno);
    struct stat st;
    const char *problem = "cannot read it";
    if (fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= PICTURE_MAX_FILE) {
        uint8_t *file = malloc((size_t)st.st_size);
        if (file == NULL) problem = "not enough memory";
        else if (fread(file, 1, (size_t)st.st_size, f) == (size_t)st.st_size) problem = picture_decode(file, (size_t)st.st_size, out);
        free(file);
    }
    fclose(f);
    return problem;
}

bool picture_name(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot && dot != name && (strcasecmp(dot, ".bmp") == 0 || strcasecmp(dot, ".png") == 0);
}
