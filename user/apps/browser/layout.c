#include "libc.h"
#include "font.h"
#include "layout.h"
#include "picture.h"
#include "theme.h"
#include "utf8.h"

#define EDGE   16                       /* around the page */
#define INDENT 28
#define CELL   18                       /* between the cells of a table */
#define PLAIN  16                       /* pieces have sizes in 16ths */

struct box {                            /* part of a piece, on one line */
    int x, w, h;
    int y, high;                        /* of its line; the box is at the bottom of that */
    int piece;
    int at, length;                     /* text: in the page's */
};

struct writer {
    struct layout *l;
    struct page *page;
    int x, y, first;                    /* where the next box goes; the first box of this line */
    int left, right;
};

static int size_of(const struct layout *l, const struct piece *p) {
    int size = (l->size * p->size + PLAIN / 2) / PLAIN;
    return size < 8 ? 8 : size;
}

/* ---- Text: in the desktop's font, or with every letter as wide ------------------------------- */

static int width_of(const struct piece *p, const char *text, int length, int size) {
    if (p->fixed) return (int)utf8_count(text, (size_t)length) * CANVAS_TEXT_W;
    return length ? font_width_of(text, (size_t)length, size) + p->bold : 0;
}

static int height_of(const struct piece *p, int size) {
    return p->fixed ? CANVAS_TEXT_H + 2 : font_height(size) + 2;
}

/* How many bytes of it fit. */
static int fit(const struct piece *p, const char *text, int length, int width, int size) {
    if (width <= 0) return 0;
    if (!p->fixed) return (int)font_fit(text, (size_t)length, width - p->bold, size);
    int n = 0;
    for (int left = width / CANVAS_TEXT_W; left > 0 && n < length; left--) n = (int)utf8_after(text, (size_t)n);
    return n < length ? n : length;
}

/* ---- Lines ---------------------------------------------------------------------------------------- */

static struct box *add(struct writer *w, int piece, int width, int height) {
    struct layout *l = w->l;
    if (l->count == l->room && !l->full) {
        int next = l->room * 2 + 256;
        struct box *boxes = realloc(l->boxes, (size_t)next * sizeof(*boxes));
        if (boxes) {
            l->boxes = boxes;
            l->room = next;
        }
        l->full = boxes == NULL;
    }
    if (l->full) return NULL;
    struct box *b = &l->boxes[l->count++];
    *b = (struct box){ .x = w->x, .w = width, .h = height, .y = w->y, .piece = piece };
    w->x += width;
    return b;
}

static void end_line(struct writer *w, int least) {
    struct layout *l = w->l;
    int high = least;
    for (int i = w->first; i < l->count; i++) if (l->boxes[i].h > high) high = l->boxes[i].h;
    int shift = w->first < l->count && w->page->pieces[l->boxes[w->first].piece].center ? (w->right - w->x) / 2 : 0;
    for (int i = w->first; i < l->count; i++) {
        l->boxes[i].high = high;
        if (shift > 0) l->boxes[i].x += shift;
    }
    w->y += high;
    w->x = w->left;
    w->first = l->count;
}

/* What follows piece `i` without a space between them, as the '.' after a
   link: how wide that is up to its first space. */
static int glued(const struct writer *w, int i) {
    const struct page *page = w->page;
    int width = 0;
    for (int next = i + 1; next < page->count && next < i + 8; next++) {
        const struct piece *p = &page->pieces[next];
        if (p->kind == PIECE_PLACE) continue;
        if (p->kind != PIECE_TEXT) break;
        const char *text = page->text + p->at, *space = memchr(text, ' ', (size_t)p->length);
        int length = space ? (int)(space - text) : p->length;
        if (length > 200) break;
        width += width_of(p, text, length, size_of(w->l, p));
        if (space) break;
    }
    return width;
}

/* The last space in the first `n` bytes: how many come before it, or -1. */
static int last_space(const char *text, int n) {
    while (n > 0 && text[n - 1] != ' ') n--;
    return n - 1;
}

static void put_text(struct writer *w, int i) {
    const struct piece *p = &w->page->pieces[i];
    const char *text = w->page->text + p->at;
    int size = size_of(w->l, p), at = 0, after = p->length && text[p->length - 1] != ' ' ? glued(w, i) : 0;
    while (at < p->length && !w->l->full) {
        bool fresh = w->first == w->l->count;               /* nothing on this line yet */
        if (fresh && !p->fixed) while (at < p->length && text[at] == ' ') at++;     /* not at its start */
        if (at == p->length) break;
        const char *rest = text + at;
        int left = p->length - at, room = w->right - w->x, n = fit(p, rest, left, room, size), next;
        if (n == left && (after == 0 || width_of(p, rest, left, size) + after <= room)) next = n;       /* all of it */
        else {
            if (n < left && rest[n] == ' ') next = n;       /* the line ends between two words */
            else next = n = last_space(rest, n);
            if (n < 0 && !fresh) {                          /* not even one word */
                end_line(w, 0);
                continue;
            }
            if (n < 0) {                                    /* a word longer than a line */
                n = next = fit(p, rest, left, room, size);
                if (n == 0) n = next = (int)utf8_after(rest, 0);
            } else next = n + 1;
        }
        struct box *b = n > 0 ? add(w, i, width_of(p, rest, n, size), height_of(p, size)) : NULL;
        if (b) {
            b->at = p->at + at;
            b->length = n;
        }
        at += next;
        if (at < p->length || next > n) end_line(w, height_of(p, size));
    }
}

/* ---- Pictures ---------------------------------------------------------------------------------------- */

static void put_picture(struct writer *w, int i) {
    const struct piece *p = &w->page->pieces[i];
    struct page_picture *pic = &w->page->pictures[p->which];
    int wide = pic->width, high = pic->height, room = w->right - w->left, size = size_of(w->l, p);
    if (pic->picture.pixels) {                              /* one of the two may be missing */
        int64_t real_w = pic->picture.width, real_h = pic->picture.height;
        if (wide == 0) wide = high ? (int)(real_w * high / real_h) : (int)real_w;
        if (high == 0) high = (int)(real_h * wide / real_w);
    } else if (wide == 0 || high == 0) {                    /* only its words, until it is there */
        const char *says = w->page->words + pic->says;
        if (!says[0]) return;
        wide = font_width(says, size) + 12;
        high = font_height(size) + 6;
        if (wide > room) wide = room;
    }
    if (wide > room) {
        high = (int)((int64_t)high * room / wide);
        wide = room;
    }
    if (wide < 1) wide = 1;
    if (high < 1) high = 1;
    if (high > 2 * PICTURE_MAX_SIDE) high = 2 * PICTURE_MAX_SIDE;
    if (w->x + wide > w->right && w->first < w->l->count) end_line(w, 0);
    add(w, i, wide, high);
    if (pic->shown.width == wide && pic->shown.height == high) return;
    free(pic->shown.pixels);
    pic->shown = (struct canvas){ 0 };
    if (pic->picture.pixels && wide <= pic->picture.width && high <= pic->picture.height &&
        (wide < pic->picture.width || high < pic->picture.height)) {
        pic->shown = canvas_shrink(&pic->picture, wide, high);
    }
}

/* ---- The whole page ----------------------------------------------------------------------------------- */

void layout_make(struct layout *l, struct page *page, int width, int size) {
    struct writer w = { .l = l, .page = page, .x = EDGE, .y = EDGE, .left = EDGE, .right = width - EDGE };
    int plain = font_height(size) + 2;
    l->count = 0;
    l->full = false;
    l->size = size;
    free(l->places);
    l->places = calloc((size_t)page->place_count + 1, sizeof(*l->places));
    w.first = 0;
    for (int i = 0; i < page->count && !l->full; i++) {
        const struct piece *p = &page->pieces[i];
        if (w.first == l->count) {                          /* a new line starts where this piece says */
            w.left = EDGE + p->indent * INDENT;
            if (w.left > w.right - 120) w.left = w.right > EDGE + 120 ? w.right - 120 : EDGE;
            w.x = w.left;
        }
        bool empty = w.first == l->count;
        switch ((enum piece_kind)p->kind) {
        case PIECE_TEXT:
            put_text(&w, i);
            break;
        case PIECE_BREAK:
            end_line(&w, empty ? plain : 0);
            break;
        case PIECE_BLOCK:
            if (!empty) end_line(&w, 0);
            if (l->count) w.y += size * p->gap / PLAIN;
            break;
        case PIECE_RULE:
            if (!empty) end_line(&w, 0);
            w.x = EDGE;
            add(&w, i, w.right - EDGE, size);
            end_line(&w, 0);
            break;
        case PIECE_GAP:
            w.x += CELL;
            break;
        case PIECE_PICTURE:
            put_picture(&w, i);
            break;
        case PIECE_PLACE:
            if (l->places) l->places[p->which] = w.y;
            break;
        }
    }
    if (w.first < l->count) end_line(&w, 0);
    l->height = w.y + EDGE;
}

void layout_free(struct layout *l) {
    free(l->boxes);
    free(l->places);
    *l = (struct layout){ 0 };
}

/* The first box whose line ends below `y`. */
static int first_below(const struct layout *l, int y) {
    int low = 0, high = l->count;
    while (low < high) {
        int middle = low + (high - low) / 2;
        if (l->boxes[middle].y + l->boxes[middle].high > y) high = middle;
        else low = middle + 1;
    }
    return low;
}

/* A quarter of the way from the accent to the ink: words in the accent alone are too pale to read. */
static uint32_t link_colour(void) {
    uint32_t a = theme()->accent, b = theme()->ink, out = 0;
    for (int shift = 0; shift < 24; shift += 8) out |= (((a >> shift & 255) * 3 + (b >> shift & 255)) / 4) << shift;
    return out;
}

static void draw_fixed(struct canvas *c, int x, int y, const char *text, int length, uint32_t ink) {
    char part[256];
    while (length > 0) {                                    /* canvas_text wants a '\0' at the end */
        int n = 0;
        while (n < length && n < (int)sizeof(part) - 4) n = (int)utf8_after(text, (size_t)n);
        if (n > length) n = length;
        memcpy(part, text, (size_t)n);
        part[n] = '\0';
        canvas_text(c, x, y, part, ink, 1);
        x += canvas_text_width(part, 1);
        text += n;
        length -= n;
    }
}

static void draw_picture(struct canvas *c, const struct page *page, const struct box *b, int y, int size, uint32_t ink) {
    const struct page_picture *pic = &page->pictures[page->pieces[b->piece].which];
    if (pic->picture.pixels) {
        canvas_image(c, b->x, y, b->w, b->h, pic->shown.pixels ? &pic->shown : &pic->picture);
        return;
    }
    canvas_round(c, b->x, y, b->w, b->h, 4, theme()->edge, 255);
    canvas_round(c, b->x + 1, y + 1, b->w - 2, b->h - 2, 3, theme()->field, 255);
    struct canvas in = canvas_part(c, b->x + 1, y + 1, b->w - 2, b->h - 2);
    if (in.width) font_draw_in(&in, 5, b->h > 60 ? 6 : 2, b->w - 10, page->words + pic->says, ink, size);
}

void layout_draw(const struct layout *l, const struct page *page, struct canvas *c, int top) {
    const struct theme *th = theme();
    uint32_t links = link_colour();
    for (int i = first_below(l, top); i < l->count && l->boxes[i].y < top + c->height; i++) {
        const struct box *b = &l->boxes[i];
        const struct piece *p = &page->pieces[b->piece];
        int y = b->y + b->high - b->h - top;
        uint32_t ink = p->link >= 0 ? links : th->ink;
        if (p->kind == PIECE_RULE) canvas_fill(c, b->x, y + b->h / 2, b->w, 1, th->edge);
        else if (p->kind == PIECE_PICTURE) draw_picture(c, page, b, y, th->text_size, p->link >= 0 ? links : th->dim);
        else {
            const char *text = page->text + b->at;
            if (p->fixed) draw_fixed(c, b->x, y, text, b->length, ink);
            else font_draw_part(c, b->x, y, text, (size_t)b->length, ink, size_of(l, p));
            if (p->bold && !p->fixed) font_draw_part(c, b->x + 1, y, text, (size_t)b->length, ink, size_of(l, p));
            if (p->bold && p->fixed) draw_fixed(c, b->x + 1, y, text, b->length, ink);
            if (p->link >= 0) canvas_fill(c, b->x, y + b->h - 3, b->w, 1, ink);
        }
    }
}

int layout_link(const struct layout *l, const struct page *page, int x, int y) {
    for (int i = first_below(l, y); i < l->count && l->boxes[i].y <= y; i++) {
        const struct box *b = &l->boxes[i];
        if (x >= b->x && x < b->x + b->w && y >= b->y + b->high - b->h) return page->pieces[b->piece].link;
    }
    return -1;
}

/* The first box of a piece, or of the next one that has any. */
static int first_of(const struct layout *l, int piece) {
    int low = 0, high = l->count;
    while (low < high) {
        int middle = low + (high - low) / 2;
        if (l->boxes[middle].piece >= piece) high = middle;
        else low = middle + 1;
    }
    return low;
}

struct spot layout_spot(const struct layout *l, int y) {
    int at = first_below(l, y);
    if (at == l->count) return (struct spot){ 0, y };
    int piece = l->boxes[at].piece;
    return (struct spot){ piece, y - l->boxes[first_of(l, piece)].y };
}

int layout_find(const struct layout *l, struct spot spot) {
    int at = first_of(l, spot.piece);
    return at == l->count ? l->height : l->boxes[at].y + spot.down;
}

int layout_place(const struct layout *l, const struct page *page, const char *name) {
    if (l->places == NULL) return -1;
    for (int i = 0; i < page->place_count; i++) if (strcmp(page->words + page->places[i], name) == 0) return l->places[i];
    return -1;
}
