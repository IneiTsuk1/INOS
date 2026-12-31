/* Glass and shadows: for what floats above the windows. What programs draw
   is never glass: it stays easy to read (docs/desktop.md).

   Glass shows what is behind it, blurred and tinted. The blur looks at
   nothing outside the glass, so what a piece looks like depends only on the
   pixels under it. But it does depend on all of them: when one changes, the
   whole piece is drawn again (compose.c, compose_around). */
#include "desktop.h"

#define STEP  4                     /* the blur works on squares of this many pixels */
#define REACH 3                     /* and mixes this many squares on each side, twice */

struct sums { uint32_t red, green, blue; };

/* The mean of up to 2 REACH + 1 cells around each of `count`, `apart` cells
   from one to the next. */
static void blur_line(uint32_t *cells, int count, int apart, uint32_t *line) {
    struct sums s = { 0 };
    int in = 0;
    for (int i = 0; i < count; i++) line[i] = cells[i * apart];
    for (int i = -REACH; i < count; i++) {
        if (i + REACH < count) {
            uint32_t c = line[i + REACH];
            s.red += c >> 16 & 0xFF; s.green += c >> 8 & 0xFF; s.blue += c & 0xFF;
            in++;
        }
        if (i - REACH - 1 >= 0) {
            uint32_t c = line[i - REACH - 1];
            s.red -= c >> 16 & 0xFF; s.green -= c >> 8 & 0xFF; s.blue -= c & 0xFF;
            in--;
        }
        uint32_t n = (uint32_t)in;
        if (i >= 0) cells[i * apart] = s.red / n << 16 | s.green / n << 8 | s.blue / n;
    }
}

/* The picture under the glass, one cell for each square, blurred. The cells
   are ours until the next call; NULL if there is no memory for them. */
static uint32_t *blurred(const struct canvas *c, int columns, int rows) {
    static uint32_t *cells;
    static size_t room;
    size_t longest = (size_t)(columns > rows ? columns : rows), need = (size_t)columns * (size_t)rows + longest;
    if (need > room) {
        uint32_t *more = realloc(cells, need * sizeof(*cells));
        if (more == NULL) return NULL;
        cells = more;
        room = need;
    }
    for (int row = 0; row < rows; row++) {
        for (int column = 0; column < columns; column++) {
            struct sums s = { 0 };
            uint32_t n = 0;
            for (int y = row * STEP; y < (row + 1) * STEP && y < c->height; y++) {
                const uint32_t *p = c->pixels + (size_t)y * (size_t)c->pitch;
                for (int x = column * STEP; x < (column + 1) * STEP && x < c->width; x++, n++) {
                    s.red += p[x] >> 16 & 0xFF; s.green += p[x] >> 8 & 0xFF; s.blue += p[x] & 0xFF;
                }
            }
            cells[row * columns + column] = s.red / n << 16 | s.green / n << 8 | s.blue / n;
        }
    }
    uint32_t *line = cells + (size_t)columns * (size_t)rows;
    for (int pass = 0; pass < 2; pass++) {
        for (int row = 0; row < rows; row++) blur_line(cells + row * columns, columns, 1, line);
        for (int column = 0; column < columns; column++) blur_line(cells + column, rows, columns, line);
    }
    return cells;
}

void draw_glass(struct canvas *on, struct rect r, int ox, int oy, int radius, int tint) {
    const struct theme *th = theme();
    int x = r.x - ox, y = r.y - oy, columns = (r.w + STEP - 1) / STEP, rows = (r.h + STEP - 1) / STEP;
    if (r.w <= 0 || r.h <= 0) return;
    struct canvas under = canvas_part(on, x, y, r.w, r.h);
    uint32_t *cells = under.width == r.w && under.height == r.h ? blurred(&under, columns, rows) : NULL;
    if (cells == NULL) {                        /* the tint alone */
        canvas_round(on, x, y, r.w, r.h, radius, th->panel, 230);
        return;
    }
    struct canvas small = { cells, columns, rows, columns };
    uint32_t line[256];
    for (int row = 0; row < r.h; row++) {
        uint32_t *p = under.pixels + (size_t)row * (size_t)under.pitch;
        int sheen = row < r.h / 2 ? SHEEN - SHEEN * 2 * row / r.h : 0;
        bool corners = row < radius || row >= r.h - radius;
        for (int from = 0; from < r.w; from += 256) {   /* a part of the row at a time: `line` is small */
            int n = r.w - from < 256 ? r.w - from : 256;
            struct canvas strip = { line, n, 1, n };
            canvas_photo(&strip, -from, -row, columns * STEP, rows * STEP, &small);
            canvas_fill_alpha(&strip, 0, 0, n, 1, th->panel, tint);
            if (sheen) canvas_fill_alpha(&strip, 0, 0, n, 1, th->panel_edge, sheen);
            for (int i = 0; i < n; i++) {
                int cover = corners ? canvas_round_cover(from + i, row, r.w, r.h, radius) : 255;
                if (cover == 255) p[from + i] = line[i];
                else if (cover) canvas_fill_alpha(&under, from + i, row, 1, 1, line[i], cover);
            }
        }
    }
}

/* Light along the edge of the glass: brightest at the top. */
void draw_glass_edge(struct canvas *on, struct rect r, int ox, int oy, int radius) {
    uint32_t light = theme()->panel_edge;
    int x = r.x - ox, y = r.y - oy;
    for (int row = 0; row < r.h; row++) {
        int alpha = 110 - 70 * row / r.h;
        bool ends = row < radius || row >= r.h - radius;
        for (int i = 0; i < r.w; i++) {
            if (!ends && i == 1) i = r.w - 1;   /* between the corners: only the two sides */
            int cover = canvas_round_cover(i, row, r.w, r.h, radius) -
                        canvas_round_cover(i - 1, row - 1, r.w - 2, r.h - 2, radius - 1);
            if (cover > 0) canvas_fill_alpha(on, x + i, y + row, 1, 1, light, alpha * cover / 255);
        }
    }
}

/* ---- Shadows ---------------------------------------------------------------------------- */

struct rect with_shadow(struct rect r) {
    return (struct rect){ r.x - SHADOW, r.y - SHADOW + SHADOW_DOWN, r.w + 2 * SHADOW, r.h + 2 * SHADOW };
}

/* How far outside `size` pixels from `start` this is; 0: inside. */
static int outside(int at, int start, int size) {
    return at < start ? start - at : at >= start + size ? at - (start + size - 1) : 0;
}

#define UNDER PANEL_RADIUS          /* the roundest corners */

/* Around a rectangle, and under its corners, but not under
   the rest of it: it would not show. */
void draw_shadow(struct canvas *on, struct rect r, int ox, int oy) {
    static uint8_t dark[RADIUS + SHADOW + 1][RADIUS + SHADOW + 1];
    if (dark[0][0] == 0) {                      /* by how far one is from the middle part, both ways */
        for (int i = 0; i <= RADIUS + SHADOW; i++) {
            for (int j = 0; j <= RADIUS + SHADOW; j++) {
                float away = (sqrtf((float)(i * i + j * j)) - RADIUS) / SHADOW;
                float left = away < 0 ? 1 : away > 1 ? 0 : 1 - away;
                dark[i][j] = (uint8_t)(80 * left * left);
            }
        }
    }
    struct rect s = with_shadow(r);
    int x0 = s.x > ox ? s.x : ox, x1 = s.x + s.w < ox + on->width ? s.x + s.w : ox + on->width;
    int y0 = s.y > oy ? s.y : oy, y1 = s.y + s.h < oy + on->height ? s.y + s.h : oy + on->height;
    for (int y = y0; y < y1; y++) {
        const uint8_t *row = dark[outside(y, r.y + SHADOW_DOWN + RADIUS, r.h - 2 * RADIUS)];
        bool beside = y >= r.y && y < r.y + r.h;
        uint32_t *p = on->pixels + (size_t)(y - oy) * (size_t)on->pitch;
        int corner = y < r.y + UNDER || y >= r.y + r.h - UNDER ? UNDER : 0;
        for (int x = x0; x < x1; x++) {
            if (beside && x >= r.x + corner && x < r.x + r.w - corner) x = r.x + r.w - corner;
            if (x >= x1) break;
            if (card_painting()) {              /* nothing is under it yet */
                p[x - ox] = (uint32_t)row[outside(x, r.x + RADIUS, r.w - 2 * RADIUS)] << 24;
                continue;
            }
            /* Black over it: what is left of red and blue, and of green. */
            uint32_t left = 256 - row[outside(x, r.x + RADIUS, r.w - 2 * RADIUS)], under = p[x - ox];
            p[x - ox] = ((under & 0xFF00FF) * left >> 8 & 0xFF00FF) | ((under & 0xFF00) * left >> 8 & 0xFF00);
        }
    }
}
