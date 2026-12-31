#include "virgl.h"
#include "print.h"
#include "string.h"

/* A 3D card draws triangles, each pixel of which gets its colour from a small program (a
   "shader"), which can look it up in a picture (a "texture"). Everything here is a
   rectangle of two triangles: a picture is a rectangle with that picture on it, and glass is
   one whose shader rounds the corners.

   The commands are words in memory: a header, with the length, and the values. Most values are
   floating point numbers. The kernel does not use the FPU, but all that we need
   are fractions of whole numbers, whose bits ratio() works out.

   The screen's picture has its first row at the bottom, as OpenGL likes it (Y_0_TOP): `flip` says so. */

enum { CREATE = 1, BIND = 2, DESTROY = 3, VIEWPORT = 4, FRAMEBUFFER = 5, VERTEX_BUFFERS = 6, DRAW = 8, WRITE = 9,
       SAMPLER_VIEWS = 10, CONSTANTS = 12, BIND_SAMPLERS = 18, BIND_SHADER = 31 };
enum { BLEND = 1, RASTERIZER = 2, DEPTH = 3, SHADER = 4, VERTEX_ELEMENTS = 5, VIEW = 6, SAMPLER = 7, SURFACE = 8 };
#define HEADER(command, object, words) ((uint32_t)(command) | (uint32_t)(object) << 8 | (uint32_t)(words) << 16)

#define FORMAT_BGRA 1
#define FORMAT_BGRX 2
#define FORMAT_FLOAT2 29
#define FORMAT_BYTE 64
#define FRAGMENT 1                      /* which shader; 0: the vertex shader */

/* Resources. The first ones are virtio_gpu.c's. */
enum { KEPT = 5, CELLS, CELLS2, VERTICES, TRIAL, PICTURES = 16 };
/* Objects have numbers of their own: these, and one for each resource with a view or a surface. */
enum { O_OVER = 1, O_COPY, O_RASTERIZER, O_DEPTH, O_ELEMENTS, O_NEAREST, O_LINEAR, O_VERTEX, O_PICTURE, O_SHRINK,
       O_BLUR, O_GLASS, O_VIEWS = 1000, O_SURFACES = 2000 };

#define VERTEX_BYTES 65536              /* a ring of rectangles, */
#define RECTANGLE 64                    /* each four corners of four numbers */
#define STEP 4                          /* the glass as user/desktop/desktop/glass.c draws it: squares of STEP pixels, */
#define REACH 3                         /* each mixed with REACH on every side, twice */
#define MARGIN 4                        /* clear cells around them, so that the blur finds nothing there */

static struct {
    bool ready;                         /* the context has all of its objects */
    uint32_t screen;                    /* resource */
    int width, height;
    int cells_w, cells_h;               /* the size of CELLS and CELLS2 */
    uint64_t memory;
    uint32_t next;                      /* free in VERTICES */
    struct { uint16_t w, h; } pictures[DRAW_PICTURES + 1];
    /* What is bound now, so as not to say it twice. */
    uint32_t target, view, blend, shader, sampler;
    int target_w, target_h;
    bool flip;
} gl;

/* ---- Numbers --------------------------------------------------------------------- */

/* The bits of the floating point number over / under. */
static uint32_t ratio(int64_t over, uint32_t under) {
    if (over == 0) return 0;
    uint32_t sign = over < 0 ? 1u << 31 : 0;
    uint64_t n = over < 0 ? (uint64_t)-over : (uint64_t)over, q;
    int exponent = 0;
    while (n < (uint64_t)under << 24) { n <<= 1; exponent--; }
    q = n / under;
    while (q >= 1u << 24) { q >>= 1; exponent++; }      /* 24 bits: the first one is not written */
    return sign | (uint32_t)(exponent + 23 + 127) << 23 | ((uint32_t)q & 0x7FFFFF);
}
#define ONE 0x3F800000u
#define HALF 0x3F000000u

/* ---- Commands ---------------------------------------------------------------------- */

/* The shaders, in TGSI, the text that virglrenderer turns into the host's own language. */
static const char vertex_shader[] =
    "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\n"
    "  0: MOV OUT[0], IN[0]\n  1: MOV OUT[1], IN[1]\n  2: END\n";

/* The picture times CONST[0], plus CONST[1]: a picture, one with less alpha, or only a colour. */
static const char picture_shader[] =
    "FRAG\nDCL IN[0], GENERIC[0], LINEAR\nDCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\n"
    "DCL CONST[0..1]\nDCL TEMP[0]\n"
    "  0: TEX TEMP[0], IN[0], SAMP[0], 2D\n  1: MAD OUT[0], TEMP[0], CONST[0], CONST[1]\n  2: END\n";

/* One cell: the mean of 4 x 4 pixels. The card gives the mean of 2 x 2 at once, between them.
   CONST[0]: a pixel to the right and down, and to the left and down. CONST[1]: from where to where the glass is.
   The CPU rounds down, so half a step less. */
static const char shrink_shader[] =
    "FRAG\nDCL IN[0], GENERIC[0], LINEAR\nDCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\n"
    "DCL CONST[0..1]\nDCL TEMP[0..2]\nIMM[0] FLT32 { 0.25, -0.00194, 1.0, 0.0 }\n"
    "  0: ADD TEMP[0], IN[0].xyxy, CONST[0]\n"
    "  1: MAX TEMP[0], TEMP[0], CONST[1].xyxy\n  2: MIN TEMP[0], TEMP[0], CONST[1].zwzw\n"
    "  3: TEX TEMP[1], TEMP[0].xyyy, SAMP[0], 2D\n  4: TEX TEMP[2], TEMP[0].zwww, SAMP[0], 2D\n"
    "  5: ADD TEMP[1], TEMP[1], TEMP[2]\n"
    "  6: ADD TEMP[0], IN[0].xyxy, -CONST[0]\n"
    "  7: MAX TEMP[0], TEMP[0], CONST[1].xyxy\n  8: MIN TEMP[0], TEMP[0], CONST[1].zwzw\n"
    "  9: TEX TEMP[2], TEMP[0].xyyy, SAMP[0], 2D\n 10: ADD TEMP[1], TEMP[1], TEMP[2]\n"
    " 11: TEX TEMP[2], TEMP[0].zwww, SAMP[0], 2D\n 12: ADD TEMP[1], TEMP[1], TEMP[2]\n"
    " 13: MAD OUT[0].xyz, TEMP[1], IMM[0].xxxx, IMM[0].yyyy\n 14: MOV OUT[0].w, IMM[0].zzzz\n 15: END\n";

/* The mean of the cells from 3 before to 3 after, CONST[0] from one to the next. Outside the glass the
   cells are clear: their alpha is 0, and they do not count. */
static const char blur_shader[] =
    "FRAG\nDCL IN[0], GENERIC[0], LINEAR\nDCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\n"
    "DCL CONST[0]\nDCL TEMP[0..2]\nIMM[0] FLT32 { 2.0, 3.0, -0.00194, 1.0 }\n"
    "  0: TEX TEMP[0], IN[0], SAMP[0], 2D\n"
    "  1: ADD TEMP[1].xy, IN[0], CONST[0]\n  2: TEX TEMP[2], TEMP[1].xyyy, SAMP[0], 2D\n  3: ADD TEMP[0], TEMP[0], TEMP[2]\n"
    "  4: ADD TEMP[1].xy, IN[0], -CONST[0]\n  5: TEX TEMP[2], TEMP[1].xyyy, SAMP[0], 2D\n  6: ADD TEMP[0], TEMP[0], TEMP[2]\n"
    "  7: MAD TEMP[1].xy, CONST[0], IMM[0].xxxx, IN[0]\n"
    "  8: TEX TEMP[2], TEMP[1].xyyy, SAMP[0], 2D\n  9: ADD TEMP[0], TEMP[0], TEMP[2]\n"
    " 10: MAD TEMP[1].xy, CONST[0], -IMM[0].xxxx, IN[0]\n"
    " 11: TEX TEMP[2], TEMP[1].xyyy, SAMP[0], 2D\n 12: ADD TEMP[0], TEMP[0], TEMP[2]\n"
    " 13: MAD TEMP[1].xy, CONST[0], IMM[0].yyyy, IN[0]\n"
    " 14: TEX TEMP[2], TEMP[1].xyyy, SAMP[0], 2D\n 15: ADD TEMP[0], TEMP[0], TEMP[2]\n"
    " 16: MAD TEMP[1].xy, CONST[0], -IMM[0].yyyy, IN[0]\n"
    " 17: TEX TEMP[2], TEMP[1].xyyy, SAMP[0], 2D\n 18: ADD TEMP[0], TEMP[0], TEMP[2]\n"
    " 19: RCP TEMP[1].x, TEMP[0].wwww\n 20: MAD OUT[0].xyz, TEMP[0], TEMP[1].xxxx, IMM[0].zzzz\n"
    " 21: MOV OUT[0].w, IMM[0].wwww\n 22: END\n";

/* IN[0] is the pixel's place on the glass. CONST[0]: from there to its place in the cells (times xy, plus zw), at
   most CONST[1]. CONST[2]: the tint. CONST[3]: the light. CONST[4]: width, height, radius, 2 / height. The last
   part is canvas_round_cover (user/lib/ui/canvas.c): how much of the pixel is inside the round corners. */
static const char glass_shader[] =
    "FRAG\nDCL IN[0], GENERIC[0], LINEAR\nDCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\n"
    "DCL CONST[0..4]\nDCL TEMP[0..2]\nIMM[0] FLT32 { 0.0, 0.5, 1.0, 0.0 }\n"
    "  0: MAD TEMP[0].xy, IN[0], CONST[0].xyyy, CONST[0].zwww\n  1: MIN TEMP[0].xy, TEMP[0], CONST[1]\n"
    "  2: TEX TEMP[0], TEMP[0].xyyy, SAMP[0], 2D\n"
    "  3: LRP TEMP[0].xyz, CONST[2].wwww, CONST[2], TEMP[0]\n"
    "  4: MAD TEMP[1].x, -IN[0].yyyy, CONST[4].wwww, IMM[0].zzzz\n  5: MAX TEMP[1].x, TEMP[1].xxxx, IMM[0].xxxx\n"
    "  6: MUL TEMP[1].x, TEMP[1].xxxx, CONST[3].wwww\n  7: LRP TEMP[0].xyz, TEMP[1].xxxx, CONST[3], TEMP[0]\n"
    "  8: ADD TEMP[2].xy, CONST[4], -IN[0]\n  9: MIN TEMP[2].xy, TEMP[2], IN[0]\n"
    " 10: ADD TEMP[2].xy, CONST[4].zzzz, -TEMP[2]\n 11: MAX TEMP[2].xy, TEMP[2], IMM[0].xxxx\n"
    " 12: DP2 TEMP[2].x, TEMP[2].xyyy, TEMP[2].xyyy\n 13: SQRT TEMP[2].x, TEMP[2].xxxx\n"
    " 14: ADD TEMP[2].x, CONST[4].zzzz, -TEMP[2].xxxx\n 15: ADD TEMP[2].x, TEMP[2].xxxx, IMM[0].yyyy\n"
    " 16: MIN TEMP[2].x, TEMP[2].xxxx, IMM[0].zzzz\n 17: MAX TEMP[2].x, TEMP[2].xxxx, IMM[0].xxxx\n"
    " 18: MOV OUT[0].xyz, TEMP[0]\n 19: MOV OUT[0].w, TEMP[2].xxxx\n 20: END\n";

static void say(uint32_t command, uint32_t object, const uint32_t *values, int count) {
    uint32_t *w = vgpu_words(count + 1);
    w[0] = HEADER(command, object, count);
    memcpy(w + 1, values, (size_t)count * 4);
}
#define SAY(command, object, ...) do { \
    const uint32_t values_[] = { __VA_ARGS__ }; \
    say(command, object, values_, (int)(sizeof(values_) / 4)); \
} while (0)

static void shader(uint32_t object, uint32_t type, const char *text) {
    uint32_t bytes = (uint32_t)strlen(text) + 1, words = (bytes + 3) / 4;
    uint32_t *w = vgpu_words((int)words + 6);
    w[0] = HEADER(CREATE, SHADER, words + 5);
    w[1] = object;
    w[2] = type;
    w[3] = bytes;
    w[4] = 400;                         /* at most so many pieces once it is translated */
    w[5] = 0;
    w[words + 5] = 0;                   /* what is after the text in its last word */
    memcpy(w + 6, text, bytes);
}

/* A resource that shaders read (a view), and one that is drawn on (a surface). */
static void view(uint32_t resource, uint32_t format) {
    SAY(CREATE, VIEW, O_VIEWS + resource, resource, format, 0, 0, 0 | 1 << 3 | 2 << 6 | 3 << 9);
}
static void surface(uint32_t resource, uint32_t format) {
    SAY(CREATE, SURFACE, O_SURFACES + resource, resource, format, 0, 0);
}
static void texture(uint32_t resource, uint32_t format, int width, int height) {
    vgpu_make(resource, 2, format, VIRGL_TARGET | VIRGL_SAMPLED, width, height, 0, 0);
    view(resource, format);
    surface(resource, format);
}

/* What is drawn next goes there. */
static void target(uint32_t resource) {
    if (resource == gl.target) return;
    bool cells = resource == CELLS || resource == CELLS2;
    gl.target = resource;
    gl.target_w = cells ? gl.cells_w : resource == TRIAL ? VIRGL_TRIAL : gl.width;
    gl.target_h = cells ? gl.cells_h : resource == TRIAL ? VIRGL_TRIAL : gl.height;
    gl.flip = resource == gl.screen;
    uint32_t half_w = ratio(gl.target_w, 2), half_h = ratio(gl.target_h, 2);
    SAY(FRAMEBUFFER, 0, 1, 0, O_SURFACES + resource);
    SAY(VIEWPORT, 0, 0, half_w, half_h, HALF, half_w, half_h, HALF);
}

static void bind(uint32_t blend, uint32_t program, uint32_t sampler, uint32_t resource) {
    if (blend != gl.blend) SAY(BIND, BLEND, blend);
    if (program != gl.shader) SAY(BIND_SHADER, 0, program, FRAGMENT);
    if (sampler != gl.sampler) SAY(BIND_SAMPLERS, 0, FRAGMENT, 0, sampler);
    if (resource != gl.view) SAY(SAMPLER_VIEWS, 0, FRAGMENT, 0, O_VIEWS + resource);
    gl.blend = blend;
    gl.shader = program;
    gl.sampler = sampler;
    gl.view = resource;
}

static void constants(const uint32_t *values, int count) {
    uint32_t *w = vgpu_words(count + 3);
    w[0] = HEADER(CONSTANTS, 0, count + 2);
    w[1] = FRAGMENT;
    w[2] = 0;
    memcpy(w + 3, values, (size_t)count * 4);
}

/* Draw the rectangle (x, y, w, h) of the target. The shader gets (left, top) at its top left corner and
   (right, bottom) at the other one, and what is between in between. */
static void rectangle(int x, int y, int w, int h, uint32_t left, uint32_t top, uint32_t right, uint32_t bottom) {
    uint32_t across = (uint32_t)gl.target_w, down = (uint32_t)gl.target_h;
    int side = gl.flip ? -1 : 1;        /* -1 to 1 from one end of the target to the other */
    uint32_t x0 = ratio(2 * (int64_t)x - across, across), x1 = ratio(2 * ((int64_t)x + w) - across, across);
    uint32_t y0 = ratio(side * (2 * (int64_t)y - down), down), y1 = ratio(side * (2 * ((int64_t)y + h) - down), down);
    if (gl.next + RECTANGLE > VERTEX_BYTES) gl.next = 0;
    SAY(WRITE, 0, VERTICES, 0, 0, 0, 0, gl.next, 0, 0, RECTANGLE, 1, 1,
        x0, y0, left, top, x1, y0, right, top, x0, y1, left, bottom, x1, y1, right, bottom);
    uint32_t first = gl.next / (RECTANGLE / 4);
    SAY(DRAW, 0, first, 4, 5, 0, 1, 0, 0, 0, 0, first, first + 3, 0);   /* 5: two triangles, as a strip */
    gl.next += RECTANGLE;
}

/* A part of a texture of tw x th pixels, pixel for pixel. */
static void copy(int x, int y, int w, int h, int from_x, int from_y, int tw, int th, bool flipped) {
    uint32_t across = (uint32_t)tw, down = (uint32_t)th;
    int low = from_y + h;
    rectangle(x, y, w, h, ratio(from_x, across), ratio(flipped ? th - from_y : from_y, down),
              ratio(from_x + w, across), ratio(flipped ? th - low : low, down));
}

/* Four numbers from 0 to 1: red, green, blue, alpha. */
static void split(uint32_t colour, uint32_t *to) {
    to[0] = ratio(colour >> 16 & 255, 255);
    to[1] = ratio(colour >> 8 & 255, 255);
    to[2] = ratio(colour & 255, 255);
    to[3] = ratio(colour >> 24, 255);
}

/* ---- What can be drawn ----------------------------------------------------------------- */

static void fill(int x, int y, int w, int h, uint32_t colour, uint32_t blend) {
    uint32_t c[8] = { 0 };
    split(colour, c + 4);
    /* The shader looks at some texture in any case: not one that is drawn on now. */
    bind(blend, O_PICTURE, O_NEAREST, gl.target == KEPT ? CELLS : KEPT);
    constants(c, 8);
    rectangle(x, y, w, h, 0, 0, 0, 0);
}

static void picture(const struct display_draw *d) {
    const struct display_rect *r = &(struct display_rect){ d->x, d->y, d->width, d->height };
    const uint32_t c[8] = { ONE, ONE, ONE, ratio(d->colour >> 24, 255), 0, 0, 0, 0 };
    bind(O_OVER, O_PICTURE, O_NEAREST, PICTURES + d->picture);
    constants(c, 8);
    copy(r->x, r->y, r->width, r->height, d->from_x, d->from_y, gl.pictures[d->picture].w, gl.pictures[d->picture].h, false);
}

/* From the screen to KEPT, or back over it. */
static void keep(const struct display_rect *r) {
    const uint32_t c[8] = { ONE, ONE, ONE, 0, 0, 0, 0, ONE };
    target(KEPT);
    bind(O_COPY, O_PICTURE, O_NEAREST, gl.screen);
    constants(c, 8);
    copy(r->x, r->y, r->width, r->height, r->x, r->y, gl.width, gl.height, true);
}
static void bring_back(const struct display_draw *d) {
    const struct display_rect *r = &(struct display_rect){ d->x, d->y, d->width, d->height };
    const uint32_t c[8] = { ONE, ONE, ONE, 0, 0, 0, 0, ratio(d->colour >> 24, 255) };
    bind(O_OVER, O_PICTURE, O_NEAREST, KEPT);
    constants(c, 8);
    copy(r->x, r->y, r->width, r->height, r->x, r->y, gl.width, gl.height, false);
}

static int least(int a, int b) { return a < b ? a : b; }
static int most(int a, int b) { return a > b ? a : b; }

static void glass(const struct display_draw *d) {
    struct display_rect r = { d->x, d->y, d->width, d->height };
    int columns = (r.width + STEP - 1) / STEP, rows = (r.height + STEP - 1) / STEP;
    uint32_t w = (uint32_t)gl.width, h = (uint32_t)gl.height, cw = (uint32_t)gl.cells_w, ch = (uint32_t)gl.cells_h;
    for (int i = 0; i < 2; i++) {
        target(i ? CELLS2 : CELLS);
        fill(0, 0, columns + 2 * MARGIN, rows + 2 * MARGIN, 0, O_COPY);
    }
    /* The screen, a cell for each square. In its texture y goes up. */
    int x0 = most(r.x, 0), y0 = most(r.y, 0), x1 = least(r.x + r.width, gl.width), y1 = least(r.y + r.height, gl.height);
    const uint32_t shrink[8] = {
        ratio(1, w), ratio(1, h), ratio(-1, w), ratio(1, h),
        ratio(2 * x0 + 1, 2 * w), ratio(2 * (gl.height - y1) + 1, 2 * h),
        ratio(2 * x1 - 1, 2 * w), ratio(2 * (gl.height - y0) - 1, 2 * h),
    };
    target(CELLS);
    bind(O_COPY, O_SHRINK, O_LINEAR, gl.screen);
    constants(shrink, 8);
    rectangle(MARGIN, MARGIN, columns, rows, ratio(r.x, w), ratio(gl.height - r.y, h),
              ratio(r.x + columns * STEP, w), ratio(gl.height - r.y - rows * STEP, h));
    for (int pass = 0; pass < 4; pass++) {          /* across, down, across, down */
        uint32_t from = pass % 2 ? CELLS2 : CELLS;
        const uint32_t step[4] = { pass % 2 ? 0 : ratio(1, cw), pass % 2 ? ratio(1, ch) : 0, 0, 0 };
        target(pass % 2 ? CELLS : CELLS2);
        bind(O_COPY, O_BLUR, O_NEAREST, from);
        constants(step, 4);
        copy(MARGIN, MARGIN, columns, rows, MARGIN, MARGIN, gl.cells_w, gl.cells_h, false);
    }
    /* Pixel 0 of the glass is the middle of cell 0, and pixel STEP that of cell 1. */
    uint32_t c[20] = {
        ratio(1, STEP * cw), ratio(1, STEP * ch), ratio(8 * MARGIN + 3, 8 * cw), ratio(8 * MARGIN + 3, 8 * ch),
        ratio(2 * (MARGIN + columns) - 1, 2 * cw), ratio(2 * (MARGIN + rows) - 1, 2 * ch), 0, 0,
    };
    split(d->colour, c + 8);
    split(d->light, c + 12);
    c[16] = ratio(r.width, 1);
    c[17] = ratio(r.height, 1);
    c[18] = ratio(d->radius, 1);
    c[19] = ratio(2, (uint32_t)r.height);
    target(gl.screen);
    bind(O_OVER, O_GLASS, O_LINEAR, CELLS);
    constants(c, 20);
    rectangle(r.x, r.y, r.width, r.height, 0, 0, c[16], c[17]);
}

/* ---- The context ------------------------------------------------------------------------- */

void virgl_reset(uint32_t screen, int width, int height, uint64_t memory) {
    memset(&gl, 0, sizeof(gl));
    gl.screen = screen;
    gl.width = width;
    gl.height = height;
    gl.memory = memory;
    gl.cells_w = (width + STEP - 1) / STEP + 2 * MARGIN;
    gl.cells_h = (height + STEP - 1) / STEP + 2 * MARGIN;
}

static void blend(uint32_t object, bool over) {
    uint32_t w[11] = { object };
    /* Source alpha and 1 - source alpha; for the alpha itself 1 and 1 - source alpha. All four channels. */
    w[3] = (over ? 1u | 0x03u << 4 | 0x13u << 9 | 0x01u << 17 | 0x13u << 22 : 0) | 0xFu << 27;
    say(CREATE, BLEND, w, 11);
    if (over) SAY(BIND, BLEND, object);
}

static void make_objects(void) {
    vgpu_make(VERTICES, 0, FORMAT_BYTE, VIRGL_VERTEX, VERTEX_BYTES, 1, 0, 0);
    view(gl.screen, FORMAT_BGRX);
    surface(gl.screen, FORMAT_BGRX);
    texture(KEPT, FORMAT_BGRX, gl.width, gl.height);
    texture(CELLS, FORMAT_BGRA, gl.cells_w, gl.cells_h);
    texture(CELLS2, FORMAT_BGRA, gl.cells_w, gl.cells_h);
    blend(O_COPY, false);
    blend(O_OVER, true);
    SAY(CREATE, DEPTH, O_DEPTH, 0, 0, 0, 0);
    SAY(BIND, DEPTH, O_DEPTH);
    SAY(CREATE, RASTERIZER, O_RASTERIZER, 1u << 1 | 1u << 29, ONE, 0, 0, ONE, 0, 0, 0);     /* pixel centres are at .5 */
    SAY(BIND, RASTERIZER, O_RASTERIZER);
    SAY(CREATE, VERTEX_ELEMENTS, O_ELEMENTS, 0, 0, 0, FORMAT_FLOAT2, 8, 0, 0, FORMAT_FLOAT2);
    SAY(BIND, VERTEX_ELEMENTS, O_ELEMENTS);
    SAY(VERTEX_BUFFERS, 0, RECTANGLE / 4, 0, VERTICES);
    for (int linear = 0; linear < 2; linear++) {    /* what is outside a texture looks like its edge */
        SAY(CREATE, SAMPLER, linear ? O_LINEAR : O_NEAREST,
            2u | 2u << 3 | 2u << 6 | (uint32_t)linear << 9 | 2u << 11 | (uint32_t)linear << 13, 0, 0, 0, 0, 0, 0, 0);
    }
    shader(O_VERTEX, 0, vertex_shader);
    shader(O_PICTURE, FRAGMENT, picture_shader);
    shader(O_SHRINK, FRAGMENT, shrink_shader);
    shader(O_BLUR, FRAGMENT, blur_shader);
    shader(O_GLASS, FRAGMENT, glass_shader);
    SAY(BIND_SHADER, 0, O_VERTEX, 0);
    gl.blend = O_OVER;
}

static void forget_picture(uint32_t number) {
    if (gl.pictures[number].w == 0) return;
    if (gl.view == PICTURES + number) gl.view = 0;
    SAY(DESTROY, VIEW, O_VIEWS + PICTURES + number);
    vgpu_unmake(PICTURES + number);
    gl.pictures[number].w = 0;
}

static void new_picture(uint32_t number, int width, int height) {
    uint32_t resource = PICTURES + number;
    vgpu_make(resource, 2, FORMAT_BGRA, VIRGL_SAMPLED, width, height, gl.memory, (uint64_t)gl.width * (uint64_t)gl.height * 4);
    view(resource, FORMAT_BGRA);
    gl.pictures[number].w = (uint16_t)width;
    gl.pictures[number].h = (uint16_t)height;
}

static void draw(const struct display_draw *d) {
    const struct display_rect *r = &(struct display_rect){ d->x, d->y, d->width, d->height };
    switch (d->what) {
    case DRAW_FORGET: for (uint32_t i = 1; i <= DRAW_PICTURES; i++) forget_picture(i); break;
    case DRAW_NEW:    new_picture(d->picture, r->width, r->height); break;
    case DRAW_FREE:   forget_picture(d->picture); break;
    case DRAW_UPLOAD: vgpu_transfer(PICTURES + d->picture, r, (uint64_t)d->from * 4, d->pitch * 4, true); break;
    case DRAW_KEEP:   keep(r); break;
    case DRAW_FILL:   target(gl.screen); fill(r->x, r->y, r->width, r->height, d->colour, O_OVER); break;
    case DRAW_PICTURE: target(gl.screen); picture(d); break;
    case DRAW_BACK:   target(gl.screen); bring_back(d); break;
    case DRAW_GLASS:  glass(d); break;
    case DRAW_SHOW:   vgpu_flush(r); break;
    }
}

/* The host says "done" to commands that it could not do. So one of each kind is drawn in the corner of the screen,
   which does not show before the next DRAW_SHOW, and then read. */
static bool try_it(const uint32_t *trial, uint64_t trial_phys) {
    const struct display_rect all = { 0, 0, VIRGL_TRIAL, VIRGL_TRIAL };
    const uint32_t half = 0x80000000;
    vgpu_make(TRIAL, 2, FORMAT_BGRA, VIRGL_TARGET | VIRGL_SAMPLED, VIRGL_TRIAL, VIRGL_TRIAL, trial_phys,
              VIRGL_TRIAL * VIRGL_TRIAL * 4);
    surface(TRIAL, FORMAT_BGRA);
    draw(&(struct display_draw){ .what = DRAW_FILL, .width = VIRGL_TRIAL, .height = VIRGL_TRIAL, .colour = 0xFF204060 });
    draw(&(struct display_draw){ .what = DRAW_GLASS, .width = VIRGL_TRIAL, .height = VIRGL_TRIAL, .colour = 0x80E0A060,
                                 .radius = 4 });
    draw(&(struct display_draw){ .what = DRAW_KEEP, .width = 8, .height = VIRGL_TRIAL });
    draw(&(struct display_draw){ .what = DRAW_FILL, .width = 16, .height = 8, .colour = 0xFFC00000 });
    draw(&(struct display_draw){ .what = DRAW_BACK, .width = 8, .height = VIRGL_TRIAL, .colour = half });
    /* The screen's corner, as a texture for the trial's picture. */
    const uint32_t c[8] = { ONE, ONE, ONE, 0, 0, 0, 0, ONE };
    target(TRIAL);
    bind(O_COPY, O_PICTURE, O_NEAREST, gl.screen);
    constants(c, 8);
    copy(0, 0, VIRGL_TRIAL, VIRGL_TRIAL, 0, 0, gl.width, gl.height, true);
    vgpu_transfer(TRIAL, &all, 0, VIRGL_TRIAL * 4, false);
    if (!vgpu_finish()) return false;
    static const struct { int x, y; uint32_t colour; } expected[] = {
        { 0, 31, 0x204060 },            /* outside the round corner */
        { 20, 20, 0x807060 },           /* glass */
        { 12, 4, 0xC00000 },            /* a colour over it */
        { 4, 4, 0xA03830 },             /* and that, half as it was before */
        { 4, 20, 0x807060 },
    };
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        uint32_t is = ((const volatile uint32_t *)trial)[expected[i].y * VIRGL_TRIAL + expected[i].x];
        for (int shift = 0; shift < 24; shift += 8) {
            int apart = (int)(is >> shift & 255) - (int)(expected[i].colour >> shift & 255);
            if (apart >= -4 && apart <= 4) continue;
            kprintf_error("virtio-gpu: the 3D card draws 0x%x where 0x%x should be (%d, %d): the CPU draws\n", is & 0xFFFFFF,
                          expected[i].colour, expected[i].x, expected[i].y);
            return false;
        }
    }
    vgpu_unmake(TRIAL);
    return true;
}

bool virgl_draw(const struct display_draw *commands, int count, uint32_t *trial, uint64_t trial_phys, bool *able) {
    if (!gl.ready) {
        memset(trial, 0, VIRGL_TRIAL * VIRGL_TRIAL * 4);
        make_objects();
        gl.ready = try_it(trial, trial_phys);
        *able = gl.ready;
        if (!gl.ready) return false;
    }
    for (int i = 0; i < count; i++) draw(&commands[i]);
    return vgpu_finish();
}
