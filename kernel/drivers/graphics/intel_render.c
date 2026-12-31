#include "intel_render.h"
#include "dma.h"
#include "fraction.h"
#include "gpu.h"
#include "intel_shaders.h"
#include "memory.h"
#include "print.h"
#include "string.h"

/* A 3D engine draws triangles, each pixel of which gets its colour from a small program (a "shader"),
   which can look it up in a picture (a "texture"). It is a row of stations: one fetches the corners, some
   can change them, one finds out which pixels are inside, then the shader runs for each of those, and the last
   station mixes its colour with what is there. Everything here is a rectangle of three corners, in
   pixels, so all stations in between are off: a picture is a rectangle with that picture on it, and glass is one
   whose shader rounds the corners.

   The commands are words in a ring: they set up a station, or start one drawing. Many of them only say where
   in memory a table with the rest is. Those tables are in `state`: some are always the same, and
   each drawing has a slot of its own for the others.

   The order of the commands, and most of their values, are those that Mesa (the graphics driver of
   Linux) gives this card for its own rectangles. Each list sets up everything, so nothing of an earlier one, or of
   a reset, can be left over. The names are those of Intel's manual (Open Source PRM, Bay Trail, volume 2). */

#define STEP GLASS_STEP
#define MARGIN 4                        /* clear cells around the glass's, so that the blur finds nothing there */
#define PITCH_STEP 64

/* ---- Tables ---- */

#define STATE_BYTES 0x10000             /* the pointers to some tables have 16 bits */
#define SLOT 256                        /* bytes for each drawing: */
#define SLOT_TARGET    0                /*   what is drawn on, */
#define SLOT_TEXTURE   32               /*   and what the shader reads: "surfaces" of 8 words */
#define SLOT_SURFACES  64               /*   where those two are */
#define SLOT_CORNERS   96               /*   3 of 4 numbers: x, y, and the two that the shader gets there */
#define SLOT_CONSTANTS 160
#define FIRST_SLOT 2                    /* before that: what is always the same */
#define BLEND_COPY     0
#define BLEND_OVER     64
#define COLOUR_CALC    128              /* zeros, */
#define DEPTH_STENCIL  192              /*   also */
#define DEPTH_RANGE    256
#define SAMPLE_NEAREST 288
#define SAMPLE_LINEAR  320
_Static_assert(SLOT_CONSTANTS + 20 * 4 <= SLOT && SLOT_CORNERS + 48 <= SLOT_CONSTANTS, "a slot has room for all of it");

#define FIRST_WORDS 300                 /* at most: before the first drawing, */
#define DRAWING_WORDS 50                /*   and for each */
#define SLOTS (STATE_BYTES / SLOT - FIRST_SLOT)
_Static_assert(FIRST_WORDS + SLOTS * DRAWING_WORDS <= INTEL_MOST_WORDS, "a list fits in the ring");

struct surface { uint32_t at, pitch; int width, height; };

enum { SHADER_PICTURE, SHADER_SHRINK, SHADER_BLUR, SHADER_GLASS, SHADERS };
static const struct { const uint32_t *by_8, *by_16; uint32_t bytes_8, bytes_16; } shaders[SHADERS] = {
    { picture_8, picture_16, sizeof(picture_8), sizeof(picture_16) },
    { shrink_8, shrink_16, sizeof(shrink_8), sizeof(shrink_16) },
    { blur_8, blur_16, sizeof(blur_8), sizeof(blur_16) },
    { glass_8, glass_16, sizeof(glass_8), sizeof(glass_16) },
};
#define SHADER_PAGES 3
#define SHADER_AFTER 192                /* the card reads ahead, so there must be something */

static struct {
    struct device_guard *guard;
    uint32_t *state;
    uint32_t shader_at[SHADERS][2];     /* after INTEL_SHADERS */
    uint32_t *memory[4];                /* of the canvas, KEPT and the two CELLS */
    uint64_t bytes[4];
    struct surface canvas, kept, cells[2];
    uint32_t pixels;
    struct picture { struct surface surface; uint64_t phys, pages; } pictures[DRAW_PICTURES + 1];

    bool open;                          /* a list was begun */
    bool failed;
    int slot;
    uint32_t target;                    /* what it draws on now */
} draws;

/* ---- Lists ----------------------------------------------------------------------- */

static void words(const uint32_t *list, int count) {
    for (int i = 0; i < count; i++) intel_word(list[i]);
}
#define WORDS(...) do { \
    const uint32_t list_[] = { __VA_ARGS__ }; \
    words(list_, (int)(sizeof(list_) / 4)); \
} while (0)

/* A command of `count` words that switches something off: only zeros after its header. */
static void off(uint32_t command, int count) {
    intel_word(command);
    for (int i = 1; i < count; i++) intel_word(0);
}

static void pipe(uint32_t what) {
    WORDS(PIPE_CONTROL, what | (what & PIPE_WRITE_NUMBER ? PIPE_USE_GTT : 0),
          what & PIPE_WRITE_NUMBER ? INTEL_STATUS + INTEL_SCRATCH : 0, 0, 0);
}

#define FORGET (PIPE_FORGET_STATE | PIPE_FORGET_CONSTANTS | PIPE_FORGET_TEXTURES | PIPE_FORGET_PROGRAMS)
#define FLUSH  (PIPE_FLUSH_TARGET | PIPE_FLUSH_DEPTH | PIPE_FLUSH_DATA)

/* What was drawn is in memory, and what is read next comes from there. */
static void settle(void) {
    pipe(PIPE_WAIT | FLUSH);
    pipe(PIPE_WAIT | PIPE_WAIT_PIXELS | FORGET);
}

#define LOAD_REGISTER(reg, value) 0x11000001, reg, value
#define PIPELINE_3D        0x69040000
#define PRIMITIVE          0x7B000005
#define CACHED             1u           /* through the engine's own large cache */

static void set_up(void) {
    /* The card's addresses may have changed, and all tables have. In this order: see Linux's gen7_emit_flush_rcs. */
    pipe(PIPE_WAIT | PIPE_WAIT_PIXELS);
    pipe(PIPE_WAIT | PIPE_FORGET_TLB | FORGET | PIPE_FORGET_VERTICES | PIPE_CLEAR_MEDIA | PIPE_WRITE_NUMBER);
    settle();
    intel_word(PIPELINE_3D);
    pipe(PIPE_WAIT | PIPE_WRITE_NUMBER);
    WORDS(PRIMITIVE, 1, 0, 0, 0, 0, 0);             /* a drawing of nothing has to follow */
    off(0x61020000, 2);                             /* STATE_SIP */

    /* The large cache: a half for the corners on their way, a half for what the shader reads. */
    pipe(PIPE_WAIT | PIPE_FLUSH_DATA);
    pipe(PIPE_WAIT | PIPE_WAIT_PIXELS | FORGET);
    pipe(PIPE_WAIT | PIPE_FLUSH_DATA);
    WORDS(LOAD_REGISTER(0xB010, 0x00D30000), LOAD_REGISTER(0xB020, 0x00880038), LOAD_REGISTER(0xB024, 0),
          LOAD_REGISTER(0x20C0, INTEL_SET(1u << 6)));       /* INSTPM: constants have whole addresses */
    off(0x790A0001, 3);                             /* AA_LINE_PARAMETERS */
    off(0x79060000, 2);                             /* POLY_STIPPLE_OFFSET */
    /* PUSH_CONSTANT_ALLOC: in KiB from where and how many, for each station. The last one is the shader's. */
    WORDS(0x79120000, 0x00000003, 0x79130000, 0x00030003, 0x79140000, 0x00060003, 0x79150000, 0x00090003,
          0x79160000, 0x000C0004);

    pipe(PIPE_WAIT | FLUSH | PIPE_WRITE_NUMBER);
    WORDS(0x61010008,                               /* STATE_BASE_ADDRESS: what other addresses count from */
          CACHED << 4 | CACHED << 8 | 1, INTEL_STATE | CACHED << 8 | 1, INTEL_STATE | CACHED << 8 | 1,
          CACHED << 8 | 1, INTEL_SHADERS | CACHED << 8 | 1, 1, 0xFFFFF001, 1, 1);
    pipe(PIPE_WAIT | FORGET | PIPE_WRITE_NUMBER);

    /* VERTEX_ELEMENTS: a corner's first four words are 0, then x, y, 0, 1, then what the shader gets. */
    WORDS(0x78090005, 0x02000000 | 133u << 16, 0x22220000, 0x02000000 | 133u << 16, 0x11230000,
          0x02000000 | 133u << 16 | 8, 0x11230000);
    intel_word(0x680B0000);                         /* VF_STATISTICS */
    pipe(PIPE_WAIT_DEPTH | PIPE_WRITE_NUMBER);
    WORDS(0x78300000, 0x04000200, 0x78310000, 0x04000000, 0x78320000, 0x04000000, 0x78330000, 0x04000000);  /* URB_VS ... */
    WORDS(0x780E0000, COLOUR_CALC | 1, 0x78250000, DEPTH_STENCIL | 1, 0x78230000, DEPTH_RANGE);
    static const uint32_t no_constants[] = { 0x78150005, 0x78190005, 0x781A0005, 0x78160005 };
    for (int i = 0; i < 4; i++) WORDS(no_constants[i], 0, 0, CACHED, 0, 0, 0);
    WORDS(0x790D0002, 0, 0x88, 0, 0x78180000, 1);   /* MULTISAMPLE: one, in the middle; SAMPLE_MASK */
    off(0x78100004, 6);                             /* VS */
    off(0x781B0005, 7);                             /* HS */
    off(0x781C0002, 4);                             /* TE */
    off(0x781D0004, 6);                             /* DS */
    off(0x781E0001, 3);                             /* STREAMOUT */
    off(0x78110005, 7);                             /* GS */
    WORDS(0x78120002, 0, 1u << 9, 0);               /* CLIP: off, and x and y are not to be divided */
    off(0x78130005, 7);                             /* SF */
    WORDS(0x781F000C, 1u << 22 | 1u << 11 | 1u << 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);    /* SBE: one for the shader */
    WORDS(0x78140001, 1u << 29 | 1u << 11, 0);      /* WM: run the shader, which wants to know where in the triangle it is */
    for (uint32_t stage = 0; stage < 4; stage++) WORDS(0x78260000 + (stage << 16), 0);  /* BINDING_TABLE_POINTERS_VS ... */
    pipe(PIPE_WAIT_DEPTH);
    pipe(PIPE_FLUSH_DEPTH);
    pipe(PIPE_WAIT | PIPE_WAIT_DEPTH);
    WORDS(0x78050005, 0xE0040000, 0, 0, 1, 0, 0);   /* DEPTH_BUFFER: none */
    off(0x78060001, 3);                             /* STENCIL_BUFFER */
    off(0x78070001, 3);                             /* HIER_DEPTH_BUFFER */
    off(0x78040001, 3);                             /* CLEAR_PARAMS */
}

static void open(void) {
    if (draws.open) return;
    intel_begin();
    set_up();
    draws.open = true;
    draws.slot = FIRST_SLOT;
    draws.target = 0;
}

/* All that was said so far is drawn. */
static bool settled(void) {
    if (draws.open) {
        intel_write_back(draws.state, (uint64_t)draws.slot * SLOT);
        draws.open = false;
        if (!intel_finish()) draws.failed = true;
    }
    return !draws.failed;
}

/* ---- A rectangle ------------------------------------------------------------------- */

static void describe(uint32_t *to, const struct surface *s) {
    memset(to, 0, 32);
    to[0] = 1u << 29 | 192u << 18 | 1u << 16;       /* two-dimensional, B8G8R8A8, rows one after the other */
    to[1] = s->at;
    to[2] = (uint32_t)(s->height - 1) << 16 | (uint32_t)(s->width - 1);
    to[3] = s->pitch - 1;
    to[5] = CACHED << 16;
}

struct look {                           /* how a rectangle is drawn */
    int shader;
    uint32_t blend, sampler;
    const uint32_t *constants;
    int count;                          /* of those: 8 or 20 */
};

/* Draw the rectangle (x, y, w, h) of `on`. The shader gets (left, top) at its top left corner and
   (right, bottom) at the other one, and what is between in between: pixels of `from`, mostly. */
static void rectangle(const struct surface *on, const struct surface *from, const struct look *look,
                      int x, int y, int w, int h, int left, int top, int right, int bottom) {
    if (draws.failed) return;
    if (draws.open && draws.slot == SLOTS + FIRST_SLOT && !settled()) return;
    open();
    uint32_t base = (uint32_t)draws.slot++ * SLOT, *slot = draws.state + base / 4;
    describe(slot + SLOT_TARGET / 4, on);
    describe(slot + SLOT_TEXTURE / 4, from);
    slot[SLOT_SURFACES / 4] = base + SLOT_TARGET;
    slot[SLOT_SURFACES / 4 + 1] = base + SLOT_TEXTURE;
    const uint32_t corners[12] = {                  /* the fourth one the card finds by itself */
        ratio(x + w, 1), ratio(y + h, 1), ratio(right, 1), ratio(bottom, 1),
        ratio(x, 1), ratio(y + h, 1), ratio(left, 1), ratio(bottom, 1),
        ratio(x, 1), ratio(y, 1), ratio(left, 1), ratio(top, 1),
    };
    memcpy(slot + SLOT_CORNERS / 4, corners, sizeof(corners));
    memcpy(slot + SLOT_CONSTANTS / 4, look->constants, (size_t)look->count * 4);

    if (draws.target != on->at) {                   /* the last one is a texture next, maybe */
        if (draws.target) settle();
        draws.target = on->at;
        WORDS(0x79000002, 0, (uint32_t)(on->height - 1) << 16 | (uint32_t)(on->width - 1), 0);  /* DRAWING_RECTANGLE */
    }
    const uint32_t *shader = draws.shader_at[look->shader];
    WORDS(0x78240000, look->blend | 1,              /* BLEND_STATE_POINTERS */
          0x78170005, ((uint32_t)look->count + 7) / 8, 0, (INTEL_STATE + base + SLOT_CONSTANTS) | CACHED, 0, 0, 0,   /* CONSTANT_PS */
          0x782F0000, look->sampler,                /* SAMPLER_STATE_POINTERS_PS */
          /* PS: one sampler, two surfaces; up to 48 at once, for 8 or 16 pixels, with constants and `p`. */
          0x78200006, shader[0], 1u << 27 | 2u << 18, 0, 47u << 24 | 1u << 11 | 1u << 10 | 3, 4u << 16 | 6, shader[0], shader[1],
          0x782A0000, base + SLOT_SURFACES,         /* BINDING_TABLE_POINTERS_PS */
          0x78080003, CACHED << 16 | 1u << 14 | 16, INTEL_STATE + base + SLOT_CORNERS,       /* VERTEX_BUFFERS */
          INTEL_STATE + base + SLOT_CORNERS + sizeof(corners) - 1, 0,
          PRIMITIVE, 15, 3, 0, 1, 0, 0);            /* a rectangle, of 3 corners, once */
}

/* ---- What can be drawn --------------------------------------------------------------- */

static void fill(const struct surface *on, int x, int y, int w, int h, uint32_t colour, uint32_t blend) {
    uint32_t c[8] = { 0 };
    split_colour(colour, c + 4);
    /* The shader looks at some texture in any case: not one that is drawn on now. */
    rectangle(on, on == &draws.kept ? &draws.canvas : &draws.kept, &(struct look){ SHADER_PICTURE, blend, SAMPLE_NEAREST, c, 8 },
              x, y, w, h, 0, 0, 0, 0);
}

/* Pixel for pixel, with this much of it. `solid`: whatever its own alpha is. */
static void copy(const struct surface *on, const struct surface *from, const struct display_draw *d, int from_x, int from_y,
                 uint32_t alpha, bool solid) {
    const uint32_t part = ratio(alpha, 255);
    const uint32_t c[8] = { FLOAT_ONE, FLOAT_ONE, FLOAT_ONE, solid ? 0 : part, 0, 0, 0, solid ? part : 0 };
    rectangle(on, from, &(struct look){ SHADER_PICTURE, BLEND_OVER, SAMPLE_NEAREST, c, 8 },
              d->x, d->y, d->width, d->height, from_x, from_y, from_x + d->width, from_y + d->height);
}

static int least(int a, int b) { return a < b ? a : b; }
static int most(int a, int b) { return a > b ? a : b; }

static void glass(const struct display_draw *d) {
    const struct surface *canvas = &draws.canvas, *cells = draws.cells;
    int columns = (d->width + STEP - 1) / STEP, rows = (d->height + STEP - 1) / STEP;
    for (int i = 0; i < 2; i++) fill(&cells[i], 0, 0, columns + 2 * MARGIN, rows + 2 * MARGIN, 0, BLEND_COPY);
    /* The part of it that is on the screen. */
    int x0 = most(d->x, 0), y0 = most(d->y, 0);
    int x1 = least(d->x + d->width, canvas->width), y1 = least(d->y + d->height, canvas->height);
    const uint32_t shrink[8] = {        /* a cell for each square */
        FLOAT_ONE, FLOAT_ONE, ratio(-1, 1), FLOAT_ONE,
        ratio(2 * x0 + 1, 2), ratio(2 * y0 + 1, 2), ratio(2 * x1 - 1, 2), ratio(2 * y1 - 1, 2),
    };
    rectangle(&cells[0], canvas, &(struct look){ SHADER_SHRINK, BLEND_COPY, SAMPLE_LINEAR, shrink, 8 }, MARGIN, MARGIN, columns, rows,
              d->x, d->y, d->x + columns * STEP, d->y + rows * STEP);
    for (int pass = 0; pass < 4; pass++) {          /* across, down, across, down */
        const uint32_t step[8] = { pass % 2 ? 0 : FLOAT_ONE, pass % 2 ? FLOAT_ONE : 0 };
        rectangle(&cells[1 - pass % 2], &cells[pass % 2], &(struct look){ SHADER_BLUR, BLEND_COPY, SAMPLE_NEAREST, step, 8 },
                  MARGIN, MARGIN, columns, rows, MARGIN, MARGIN, MARGIN + columns, MARGIN + rows);
    }
    /* Pixel 0 of the glass is the middle of cell 0, and pixel STEP that of cell 1. */
    uint32_t c[20] = {
        ratio(1, STEP), ratio(1, STEP), ratio(8 * MARGIN + 3, 8), ratio(8 * MARGIN + 3, 8),
        ratio(2 * (MARGIN + columns) - 1, 2), ratio(2 * (MARGIN + rows) - 1, 2), 0, 0,
    };
    split_colour(d->colour, c + 8);
    split_colour(d->light, c + 12);
    c[16] = ratio(d->width, 1);
    c[17] = ratio(d->height, 1);
    c[18] = ratio(d->radius, 1);
    c[19] = ratio(2, (uint32_t)d->height);
    rectangle(canvas, &cells[0], &(struct look){ SHADER_GLASS, BLEND_OVER, SAMPLE_LINEAR, c, 20 },
              x0, y0, x1 - x0, y1 - y0, x0 - d->x, y0 - d->y, x1 - d->x, y1 - d->y);
}

/* ---- Pictures -------------------------------------------------------------------------- */

/* A free place among the card's addresses for so many pages. 0: there is none. */
static uint32_t place(uint64_t pages) {
    uint64_t at = INTEL_PICTURES, bytes = pages * PAGE_SIZE;
    for (int i = 1; i <= DRAW_PICTURES; i++) {
        const struct picture *p = &draws.pictures[i];
        if (p->pages == 0 || at >= p->surface.at + p->pages * PAGE_SIZE || at + bytes <= p->surface.at) continue;
        at = p->surface.at + p->pages * PAGE_SIZE;
        i = 0;                          /* behind that one: and is it free of the others? */
    }
    return at + bytes <= INTEL_RENDER_END ? (uint32_t)at : 0;
}

static void forget_picture(struct picture *p) {
    if (p->pages == 0) return;
    settled();                          /* the card may be about to read it */
    intel_map(p->surface.at, 0, p->pages, false);
    dma_free(draws.guard, p->phys, p->pages);
    p->pages = 0;
}

static void new_picture(struct picture *p, int width, int height) {
    uint32_t pitch = ((uint32_t)width * 4 + PITCH_STEP - 1) & ~(PITCH_STEP - 1u);
    uint64_t pages = align_up((uint64_t)pitch * (uint64_t)height) / PAGE_SIZE;
    uint32_t at = place(pages);
    void *memory = at ? dma_alloc(draws.guard, pages, PAGE_SIZE, &p->phys) : NULL;
    if (memory == NULL) {
        kprintf_error("intel-gpu: no memory for a picture of %d x %d\n", width, height);
        draws.failed = true;
        return;
    }
    intel_write_back(memory, pages * PAGE_SIZE);    /* or its zeros land on the picture later */
    intel_map(at, p->phys, pages, true);
    p->pages = pages;
    p->surface = (struct surface){ at, pitch, width, height };
}

static void upload(const struct display_draw *d) {
    const struct surface *to = &draws.pictures[d->picture].surface;
    if (!settled()) return;             /* what came before is drawn with the old pixels */
    if (!intel_copy(to->at + (uint32_t)d->y * to->pitch + (uint32_t)d->x * 4, to->pitch, draws.pixels + d->from * 4, d->pitch * 4,
                    d->width, d->height)) draws.failed = true;
}

static void draw(const struct display_draw *d) {
    const struct surface *canvas = &draws.canvas;
    struct picture *p = &draws.pictures[d->picture <= DRAW_PICTURES ? d->picture : 0];
    uint32_t alpha = d->colour >> 24;
    switch (d->what) {
    case DRAW_FORGET: for (int i = 1; i <= DRAW_PICTURES; i++) forget_picture(&draws.pictures[i]); break;
    case DRAW_NEW:    new_picture(p, d->width, d->height); break;
    case DRAW_FREE:   forget_picture(p); break;
    case DRAW_UPLOAD: upload(d); break;
    case DRAW_FILL:   fill(canvas, d->x, d->y, d->width, d->height, d->colour, BLEND_OVER); break;
    case DRAW_PICTURE: copy(canvas, &p->surface, d, d->from_x, d->from_y, alpha, false); break;
    case DRAW_KEEP:   copy(&draws.kept, canvas, d, d->x, d->y, 255, true); break;
    case DRAW_BACK:   copy(canvas, &draws.kept, d, d->x, d->y, alpha, true); break;
    case DRAW_GLASS:  glass(d); break;
    }
}

/* ---- For intel_gpu.c --------------------------------------------------------------------- */

bool intel_render(const struct display_draw *commands, int count) {
    for (int i = 0; i < count && !draws.failed; i++) draw(&commands[i]);
    return settled();
}

bool intel_render_setup(struct device_guard *guard) {
    uint64_t state, code;
    draws.guard = guard;
    draws.state = dma_alloc(guard, STATE_BYTES / PAGE_SIZE, PAGE_SIZE, &state);
    uint8_t *at = dma_alloc(guard, SHADER_PAGES, PAGE_SIZE, &code);
    if (draws.state == NULL || at == NULL) return false;
    uint32_t *s = draws.state;
    s[BLEND_COPY / 4 + 1] = s[BLEND_OVER / 4 + 1] = 0xB;        /* colours stay from 0 to 1 */
    /* The colour times its alpha, plus what is there times the rest; for the alpha itself, all of it plus that. */
    s[BLEND_OVER / 4] = 1u << 31 | 1u << 30 | 1u << 20 | 19u << 15 | 3u << 5 | 19u;
    s[DEPTH_RANGE / 4 + 1] = FLOAT_ONE;
    /* Places in a texture are in pixels, and outside it looks like its edge. */
    s[SAMPLE_NEAREST / 4 + 3] = 1u << 10 | 2u << 6 | 2u << 3 | 2u;
    s[SAMPLE_LINEAR / 4] = 1u << 17 | 1u << 14;
    s[SAMPLE_LINEAR / 4 + 3] = 0x3Fu << 13 | 1u << 10 | 2u << 6 | 2u << 3 | 2u;
    uint32_t used = 0;
    for (int i = 0; i < SHADERS; i++) {
        for (int wide = 0; wide < 2; wide++) {
            uint32_t bytes = wide ? shaders[i].bytes_16 : shaders[i].bytes_8;
            if (used + bytes + SHADER_AFTER > SHADER_PAGES * PAGE_SIZE) return false;
            memcpy(at + used, wide ? shaders[i].by_16 : shaders[i].by_8, bytes);
            draws.shader_at[i][wide] = used;
            used = (used + bytes + SHADER_AFTER + 63) & ~63u;
        }
    }
    intel_write_back(at, SHADER_PAGES * PAGE_SIZE);
    intel_map(INTEL_STATE, state, STATE_BYTES / PAGE_SIZE, false);
    intel_map(INTEL_SHADERS, code, SHADER_PAGES, false);
    return true;
}

static bool memory_for(int which, struct surface *s, uint32_t at, int width, int height, uint32_t pitch) {
    uint64_t phys, bytes = align_up((uint64_t)pitch * (uint64_t)height);
    *s = (struct surface){ at, pitch, width, height };
    if (draws.memory[which]) return bytes <= draws.bytes[which];
    uint32_t *memory = dma_alloc(draws.guard, bytes / PAGE_SIZE, PAGE_SIZE, &phys);
    if (memory == NULL) return false;
    intel_write_back(memory, bytes);
    intel_map(at, phys, bytes / PAGE_SIZE, true);
    draws.memory[which] = memory;
    draws.bytes[which] = bytes;
    return true;
}

/* What this chip needs to be told once it is on: the workarounds of Linux's driver for it. */
static void prepare(void) {
    intel_write(0x2090, INTEL_SET(1u << 10));               /* 3D_CHICKEN3: no early cull */
    intel_write(0x20A0, intel_read(0x20A0) & ~0x77070u);    /* FF_THREAD_MODE */
    intel_write(0xE100, INTEL_SET(8u << 12 | 1u << 3));     /* HALF_SLICE_CHICKEN1: how it starts shaders */
    intel_write(0xE4F4, INTEL_SET(1u << 0));                /* ROW_CHICKEN2: these four keep some clocks on */
    intel_write(0x9030, intel_read(0x9030) | 1u << 11);
    intel_write(0x9404, 1u << 13);
    intel_write(0x940C, intel_read(0x940C) | 1u << 25);
    intel_write(0x229C, INTEL_SET(1u << 13 | 1u << 11));    /* GFX_MODE: it forgets addresses when it is told to */
    intel_write(0x7000, INTEL_CLEAR(1u << 0));              /* CACHE_MODE_0 */
    intel_write(0x7004, INTEL_SET(1u << 6));                /* CACHE_MODE_1 */
    intel_write(0x7008, (1u << 9 | 1u << 7) << 16 | 1u << 9);   /* GT_MODE: how it shares out the pixels */
    intel_write(0x209C, INTEL_SET(1u << 14));               /* MI_MODE */
    intel_write(0xB034, intel_read(0xB034) & ~(1u << 27));  /* L3SQCREG4 */
    (void)intel_read(0xB034);
}

bool intel_render_start(int width, int height, uint32_t pitch, uint32_t pixels) {
    draws.open = draws.failed = false;
    draws.pixels = pixels;
    draw(&(struct display_draw){ .what = DRAW_FORGET });
    int across = (width + STEP - 1) / STEP + 2 * MARGIN, down = (height + STEP - 1) / STEP + 2 * MARGIN;
    uint32_t cells_pitch = ((uint32_t)across * 4 + PITCH_STEP - 1) & ~(PITCH_STEP - 1u);
    if (!memory_for(0, &draws.canvas, INTEL_CANVAS, width, height, pitch) ||
        !memory_for(1, &draws.kept, INTEL_KEPT, width, height, pitch) ||
        !memory_for(2, &draws.cells[0], INTEL_CELLS, across, down, cells_pitch) ||
        !memory_for(3, &draws.cells[1], INTEL_CELLS + INTEL_CELLS_ROOM, across, down, cells_pitch)) return false;
    prepare();
    return true;
}

bool intel_render_trial(uint32_t *pixels) {
    const uint32_t *canvas = draws.memory[0];
    uint32_t step = draws.canvas.pitch / 4;
    if (!intel_render(drawing_trial, DRAWING_TRIAL)) return false;
    intel_write_back(canvas, (uint64_t)DRAWING_TRIAL_SIZE * draws.canvas.pitch);
    if (!drawing_trial_right(canvas, step, "intel-gpu")) return false;
    /* And a picture, whose pixels are only in the CPU's cache yet: solid, half and clear. */
    enum { SIDE = 8 };
    static const uint32_t looks[3] = { 0xFF3060C0, 0x803060C0, 0x003060C0 }, expected[3] = { 0x3060C0, 0x186060, 0x006000 };
    for (int i = 0; i < SIDE * SIDE; i++) pixels[i] = looks[i % 3];
    const struct display_draw commands[] = {
        { .what = DRAW_FILL, .width = SIDE, .height = SIDE, .colour = 0xFF006000 },
        { .what = DRAW_NEW, .picture = 1, .width = SIDE + 2, .height = SIDE + 1 },
        { .what = DRAW_UPLOAD, .picture = 1, .x = 2, .y = 1, .width = SIDE, .height = SIDE, .pitch = SIDE },
        { .what = DRAW_PICTURE, .picture = 1, .width = SIDE, .height = SIDE, .from_x = 2, .from_y = 1, .colour = 0xFF000000 },
        { .what = DRAW_FREE, .picture = 1 },
    };
    if (!intel_render(commands, 5)) return false;
    intel_write_back(canvas, (uint64_t)SIDE * draws.canvas.pitch);
    for (uint32_t i = 0; i < SIDE * SIDE; i++) {
        uint32_t is = ((const volatile uint32_t *)canvas)[i / SIDE * step + i % SIDE];
        for (int shift = 0; shift < 24; shift += 8) {
            int apart = (int)(is >> shift & 255) - (int)(expected[i % 3] >> shift & 255);
            if (apart >= -2 && apart <= 2) continue;
            kprintf_error("intel-gpu: a picture has 0x%x where 0x%x should be (%u, %u)\n", is & 0xFFFFFF, expected[i % 3],
                          i % SIDE, i / SIDE);
            return false;
        }
    }
    return true;
}

void intel_render_gone(void) { memset(&draws, 0, sizeof(draws)); }
