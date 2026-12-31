#include "intel_gpu.h"
#include "intel_render.h"
#include "dma.h"
#include "gfx.h"
#include "gpu.h"
#include "inos/errno.h"
#include "lock.h"
#include "log.h"
#include "memory.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"

/* The graphics in Intel's Bay Trail processors (Gen7; "Valley View" in Linux). Four
   parts of it are used, each on its own:

   The display engine reads a picture from memory, again and again, and sends it to the
   monitor. There is one such "pipe" for each monitor. The firmware has set one up, with
   the panel, its clocks and its framebuffer; we leave all of that, and only tell its
   "plane" to read another picture. The new address counts from the next refresh on, so
   nobody sees half a frame. There are two pictures: while one shows, we fill the other.

   The cursor is a small picture that the same pipe draws over the plane.

   The blitter copies rectangles in memory. It takes commands from a ring.

   The 3D engine ("render") draws, for display_draw. It has a ring too; intel_render.c is about
   what goes in there.

   All of them use addresses of the card's own (its GTT, a table with an entry for each
   4 KiB page), not physical ones. The firmware's framebuffer is at the beginning, and
   what is ours comes 64 MiB further. The display engine reaches only the first 512 MiB: past
   them it shows whatever memory it comes upon (as seen on a Celeron N2840; Linux keeps to the
   first 256 MiB). The blitter reaches everything.

   This card shares the memory with the CPU but does not look in the CPU's caches, except
   where the blitter goes through an entry with GTT_SNOOP. So the CPU has to write back
   what it wrote for the others to see.

   The register names are those of Intel's manual (Open Source PRM, Bay Trail). */

#define MEGABYTE (1ull << 20)

/* ---- Registers ---- */

#define FORCEWAKE_RENDER   0x1300B0     /* keeps a part awake; the answer is 4 bytes on */
#define FORCEWAKE_MEDIA    0x1300B8     /* the blitter is in this one */
#define GFX_FLSH_CNTL      0x101008     /* 1: look at the GTT again */
#define GDRST              0x941C       /* resets a part, */
#define RENDER_HWS_PGA     0x4080       /* the page for each one's numbers */
#define BLT_HWS_PGA        0x4280
/* Of a ring, after the `registers` of its engine. */
#define RING_TAIL          0x30
#define RING_HEAD          0x34
#define RING_START         0x38
#define RING_CTL           0x3C
#define RING_IPEHR         0x68         /* the command it is at */
#define RING_ACTHD         0x74         /* and where that is */
#define RING_MI_MODE       0x9C
#define RING_MODE          0x29C
#define RING_VALID         1u
#define MODE_IDLE          (1u << 9)
#define STOP_RING          (1u << 8)
#define PPGTT_ENABLE       (1u << 9)
/* Registers where each bit is written only if the bit 16 above it is set. */
#define SET(bits)          INTEL_SET(bits)
#define CLEAR(bits)        INTEL_CLEAR(bits)

/* Of the first pipe. The second one's are `card.pipe` * PIPE_STEP further, or as said. */
#define DISPLAY            0x180000
#define PIPE_STEP          0x1000
#define PIPESRC            (DISPLAY + 0x6001C)
#define PIPECONF           (DISPLAY + 0x70008)
#define PIPESTAT           (DISPLAY + 0x70024)      /* bit 31: a picture came too slowly from memory */
#define PIPEFRAME          (DISPLAY + 0x70040)      /* how many pictures it has sent */
#define DSPCNTR            (DISPLAY + 0x70180)
#define DSPLINOFF          (DISPLAY + 0x70184)
#define DSPSTRIDE          (DISPLAY + 0x70188)
#define DSPSURF            (DISPLAY + 0x7019C)      /* writing it makes the ones above count */
#define DSPTILEOFF         (DISPLAY + 0x701A4)
#define DSPSURFLIVE        (DISPLAY + 0x701AC)      /* the picture it reads now */
#define DSPARB             (DISPLAY + 0x70030)      /* only for the log */
#define FW_BLC_SELF        (DISPLAY + 0x6500)
#define CURCNTR            (DISPLAY + 0x70080)      /* second pipe: 0x40 further */
#define CURBASE            (DISPLAY + 0x70084)
#define CURPOS             (DISPLAY + 0x70088)
#define DDL                (DISPLAY + 0x70050)      /* second pipe: 4 further */
#define PWM_CTL2           (DISPLAY + 0x61250)      /* second pipe: 0x100 further */
#define PWM_CTL            (DISPLAY + 0x61254)
#define ENABLE             (1u << 31)               /* PIPECONF, DSPCNTR, PWM_CTL2 */
#define DSP_GAMMA          (1u << 30)
#define DSP_FORMAT         (0xFu << 26)
#define DSP_BGRX           (6u << 26)
#define DSP_BGRA           (7u << 26)
#define DSP_ROTATED        (1u << 15)
#define DSP_TILED          (1u << 10)
#define CUR_64_ARGB        0x27
#define CUR_GAMMA          (1u << 26)
#define DDL_CURSOR         0x82000000               /* how early it fetches: as Linux has it */

#define GGC                0x50                     /* in the configuration space: the GTT's size */
#define GTT                (2 * MEGABYTE)           /* in BAR 0, after the registers */
#define GTT_VALID          (1u << 0)
#define GTT_WRITE          (1u << 1)
#define GTT_SNOOP          (1u << 2)

/* ---- The blitter's commands ---- */

#define MI_FLUSH_DW        (0x26u << 23 | 1)        /* 3 words: wait for what is under way, */
#define FLUSH_FORGET_TLB   (1u << 18)               /*   forget the GTT's entries: only if it writes a number too */
#define FLUSH_WRITE_NUMBER (1u << 14 | 1u << 21)    /*   then write a number in the page of BLT_HWS_PGA */
#define FLUSH_USE_GTT      (1u << 2)
#define XY_SRC_COPY_BLT    (2u << 29 | 0x53u << 22 | 3u << 20 | (BLIT_WORDS - 2))
#define BLIT_WORDS         8
#define BLIT_COPY_32       (3u << 24 | 0xCCu << 16)
#define BLIT_LONGEST       32764                    /* bytes in a row: a signed number of 16 bits */

#define BLIT_RING_PAGES   16
#define RENDER_RING_PAGES 32
#define NUMBER_AT   0x100                           /* the first ones in that page are the card's */
#define NOTHING_AT  INTEL_SCRATCH                   /* for a number that nobody reads */
#define MOST_WORDS  (4 + 2 * GFX_MAX_PARTS * BLIT_WORDS + 4)
_Static_assert(2 * MOST_WORDS < BLIT_RING_PAGES * PAGE_SIZE / 4, "a frame's commands fit, wherever the last ones ended");
_Static_assert(2 * (INTEL_MOST_WORDS + 5) < RENDER_RING_PAGES * PAGE_SIZE / 4, "and so does a list of drawings");

#define SMALLEST_W  1024                            /* the desktop needs so much */
#define SMALLEST_H  768
#define LARGEST     4096
#define PITCH_STEP  64                              /* the plane's, in bytes */
#define ROOM        INTEL_ROOM                      /* for one picture, of the card's addresses */
#define BASE        INTEL_BASE                      /* where ours begin */
#define SHOWN_END   (256 * MEGABYTE)                /* what the display engine reads is before this */
#define SPARE_PAGES 64                              /* the display engine reads ahead */
#define FRAME_MS    200                             /* a pipe that needs longer has stopped */
#define BLIT_MS     500
#define WAKE_US     5000
_Static_assert((uint64_t)LARGEST * LARGEST * 4 + SPARE_PAGES * PAGE_SIZE <= ROOM, "a picture fits");

/* What takes commands from a ring. */
struct engine {
    const char *name;
    uint32_t registers, status_page;    /* where its registers are, and the one for the page `status` is in */
    uint32_t reset;                     /* its bit in GDRST */
    uint32_t ring_at, status_at;        /* the card's addresses */
    uint32_t words;                     /* the ring's size */
    uint32_t *ring;
    volatile uint32_t *status;
    uint32_t tail;                      /* in the ring, in words */
    uint32_t number;                    /* the last one it was told to write */
};

struct plane { uint32_t control, offset, stride, surface, tiles, ddl, light; };

static struct {
    struct gpu gpu;
    struct device *device;
    volatile uint32_t *registers, *gtt;
    int pipe;
    int width, height;
    uint32_t pitch;                     /* bytes from one row of `frames` to the next */
    struct plane firmware;              /* as we found it */

    struct mutex commands;              /* one caller at a time */
    uint32_t *frames[2];
    uint64_t frames_phys[2];
    uint64_t frame_pages;
    uint32_t *pointer;
    struct engine blitter, render;
    bool blits;                         /* it works; else the CPU copies */
    int front;                          /* the frame that shows */
    uint32_t flipped;                   /* PIPEFRAME when we last changed that */
    struct gpu_rect last[GFX_MAX_PARTS];    /* what the other one does not have yet */
    int last_count;
    const uint32_t *picture;

    struct lock lock;                   /* guards the rest, and the registers of the display */
    bool on;
    bool shows;                         /* one of our frames, not the firmware's */
    bool dark;
    uint32_t cursor, cursor_at;         /* CURCNTR and CURPOS */
    uint64_t picture_phys, picture_bytes;   /* that the card may read, 0: none */
} card;
MUTEX_STATS(intel_gpu, &card.commands, "intel-gpu");

/* ---- Access -------------------------------------------------------------------- */

#ifdef INOS_UNIT_TEST
uint32_t simulated_read(uint32_t reg);              /* tests/unit/test_intel_gpu.c is the card */
void simulated_write(uint32_t reg, uint32_t value);
static uint32_t rd(uint32_t reg) { return simulated_read(reg); }
static void wr(uint32_t reg, uint32_t value) { simulated_write(reg, value); }
#else
static uint32_t rd(uint32_t reg) { return card.registers[reg / 4]; }
static void wr(uint32_t reg, uint32_t value) { card.registers[reg / 4] = value; }
#endif

static uint32_t of_pipe(uint32_t reg) { return reg + (uint32_t)card.pipe * PIPE_STEP; }
static uint32_t of_cursor(uint32_t reg) { return reg + (uint32_t)card.pipe * 0x40; }
static uint32_t of_ddl(void) { return DDL + (uint32_t)card.pipe * 4; }
static uint32_t of_light(uint32_t reg) { return reg + (uint32_t)card.pipe * 0x100; }

/* Short waits, with a lock held too. */
static bool becomes(uint32_t reg, uint32_t mask, uint32_t value, uint64_t us) {
    uint64_t end = tsc_now() + us * tsc_per_ms / 1000;
    for (;;) {
        bool late = tsc_now() >= end;               /* before we look: we may be held up in between */
        if ((rd(reg) & mask) == value) return true;
        if (late) return false;
        __asm__ volatile ("pause");
    }
}

/* From the CPU's caches to memory; and what is read next comes from there. */
static void write_back(const volatile void *at, uint64_t bytes) {
    const volatile uint8_t *line = (const volatile uint8_t *)((uint64_t)at & ~63ull), *end = (const volatile uint8_t *)at + bytes;
    __asm__ volatile ("mfence" : : : "memory");
    for (; line < end; line += 64) __asm__ volatile ("clflush %0" : : "m"(*line));
    __asm__ volatile ("mfence" : : : "memory");
}

/* ---- The card's addresses ------------------------------------------------------- */

#define AT_FRAME(i) ((uint32_t)(BASE + (uint64_t)(i) * ROOM))
#define AT_POINTER  AT_FRAME(2)
#define AT_RING     (AT_POINTER + (uint32_t)MEGABYTE)
#define AT_STATUS   (AT_RING + (uint32_t)MEGABYTE)
#define AT_PICTURE  (AT_STATUS + (uint32_t)MEGABYTE)
#define AT_RENDER_RING (AT_PICTURE + (uint32_t)ROOM)
#define OURS        (INTEL_RENDER_END - BASE)
_Static_assert(AT_RENDER_RING + MEGABYTE == INTEL_RENDER_AT, "what intel_render.c has comes next");
_Static_assert(AT_POINTER + MEGABYTE <= SHOWN_END, "the display engine reaches the frames and the pointer");

/* Let the card reach these pages at `address`: phys 0: none. `spare` more entries lead
   to the last page. */
static void map(uint32_t address, uint64_t phys, uint64_t pages, uint32_t rights, uint64_t spare) {
    volatile uint32_t *entry = &card.gtt[(address - BASE) / PAGE_SIZE];
    for (uint64_t i = 0; i < pages + spare; i++) {
        uint64_t page = phys + (i < pages ? i : pages - 1) * PAGE_SIZE;
        /* Bits 32 to 39 of the address have their place in bits 4 to 11. */
        entry[i] = phys ? (uint32_t)page | ((uint32_t)(page >> 28) & 0xFF0) | GTT_VALID | rights : 0;
    }
    (void)entry[0];                                 /* they have arrived */
    wr(GFX_FLSH_CNTL, 1);
    (void)rd(GFX_FLSH_CNTL);
}

void intel_map(uint32_t address, uint64_t phys, uint64_t pages, bool writes) {
    map(address, phys, pages, writes ? GTT_WRITE : 0, 0);
}
void intel_write_back(const volatile void *at, uint64_t bytes) { write_back(at, bytes); }
uint32_t intel_read(uint32_t reg) { return rd(reg); }
void intel_write(uint32_t reg, uint32_t value) { wr(reg, value); }

/* ---- The engines, with card.commands held ---------------------------------------- */

/* As far as stopping it goes. Never sleeps. False: it did not even let itself be reset. */
static bool engine_off(const struct engine *e) {
    uint32_t at = e->registers;
    wr(at + RING_MI_MODE, SET(STOP_RING));
    bool idle = becomes(at + RING_MI_MODE, MODE_IDLE, MODE_IDLE, 1000);
    wr(at + RING_HEAD, rd(at + RING_TAIL));         /* nothing left to do */
    wr(at + RING_CTL, 0);
    wr(at + RING_HEAD, 0);
    wr(at + RING_TAIL, 0);
    if (idle) return true;
    wr(GDRST, e->reset);
    return becomes(GDRST, e->reset, 0, 5000);
}

static bool engine_on(struct engine *e) {
    uint32_t at = e->registers;
    if (!engine_off(e)) return false;
    e->tail = 0;
    wr(e->status_page, e->status_at);
    (void)rd(e->status_page);
    wr(at + RING_MODE, CLEAR(PPGTT_ENABLE));        /* the GTT's addresses, not a program's */
    wr(at + RING_START, e->ring_at);
    wr(at + RING_HEAD, 0);
    wr(at + RING_TAIL, 0);
    wr(at + RING_CTL, (e->words * 4 - PAGE_SIZE) | RING_VALID);
    if (!becomes(at + RING_CTL, RING_VALID, RING_VALID, 5000)) return false;
    wr(at + RING_MI_MODE, CLEAR(STOP_RING));
    return true;
}

static void put(struct engine *e, uint32_t value) { e->ring[e->tail++] = value; }

/* Room for `count` words, all in one piece. */
static void make_room(struct engine *e, uint32_t count) {
    if (e->tail + count <= e->words) return;
    uint32_t from = e->tail;                        /* on from the beginning: it does nothing at zeros */
    while (e->tail < e->words) put(e, 0);
    write_back(&e->ring[from], (e->words - from) * 4);
    e->tail = 0;
}

/* Have it do what was put in the ring after word `from`, which ends with writing e->number, and wait. */
static bool finish(struct engine *e, uint32_t from) {
    if (e->tail % 2) put(e, 0);                     /* the ring's end goes by two words; there are an even number in all */
    write_back(&e->ring[from], (e->tail - from) * 4);
    lock_acquire(&card.lock);
    bool on = card.on;
    if (on) wr(e->registers + RING_TAIL, e->tail % e->words * 4);
    lock_release(&card.lock);
    uint64_t start = tsc_now(), end = start + BLIT_MS * tsc_per_ms;
    volatile uint32_t *number = &e->status[NUMBER_AT / 4];
    while (on) {
        uint64_t now = tsc_now();
        write_back(number, 4);
        if (*number == e->number) return true;
        if (now >= end) break;
        if (now - start < tsc_per_ms / 10) __asm__ volatile ("pause");
        else thread_sleep_ns(100000);
        on = __atomic_load_n(&card.on, __ATOMIC_ACQUIRE);
    }
    if (on) {
        kprintf_error("intel-gpu: the %s hangs: command 0x%x at 0x%x, head 0x%x, tail 0x%x\n", e->name,
                      rd(e->registers + RING_IPEHR), rd(e->registers + RING_ACTHD), rd(e->registers + RING_HEAD),
                      rd(e->registers + RING_TAIL));
    }
    return false;
}

/* ---- The render engine's ring, for intel_render.c ---- */

static uint32_t render_from;                        /* where its present list begins */

void intel_begin(void) {
    make_room(&card.render, INTEL_MOST_WORDS + 5);
    render_from = card.render.tail;
}
void intel_word(uint32_t value) { put(&card.render, value); }

bool intel_finish(void) {
    struct engine *e = &card.render;
    put(e, PIPE_CONTROL);
    put(e, PIPE_WAIT | PIPE_FLUSH_TARGET | PIPE_FLUSH_DEPTH | PIPE_FLUSH_DATA | PIPE_FLUSH | PIPE_WRITE_NUMBER | PIPE_USE_GTT);
    put(e, e->status_at + NUMBER_AT);
    put(e, ++e->number);
    put(e, 0);
    return finish(e, render_from);
}

/* ---- The blitter, with card.commands held ---------------------------------------- */

static void word(uint32_t value) { put(&card.blitter, value); }

/* Where its commands begin. */
static uint32_t begin(void) {
    make_room(&card.blitter, MOST_WORDS);
    uint32_t from = card.blitter.tail;
    word(MI_FLUSH_DW | FLUSH_FORGET_TLB | FLUSH_WRITE_NUMBER);
    word(NOTHING_AT | FLUSH_USE_GTT);
    word(0);
    word(0);
    return from;
}

static void blit(uint32_t to, uint32_t to_pitch, uint32_t from, uint32_t from_pitch, const struct gpu_rect *r) {
    word(XY_SRC_COPY_BLT);
    word(BLIT_COPY_32 | to_pitch);
    word((uint32_t)r->y << 16 | (uint32_t)r->x);
    word((uint32_t)(r->y + r->h) << 16 | (uint32_t)(r->x + r->w));
    word(to);
    word((uint32_t)r->y << 16 | (uint32_t)r->x);
    word(from_pitch);
    word(from);
}

static bool blits_done(uint32_t from) {
    word(MI_FLUSH_DW | FLUSH_WRITE_NUMBER);
    word(NUMBER_AT | FLUSH_USE_GTT);
    word(++card.blitter.number);
    word(0);
    return finish(&card.blitter, from);
}

bool intel_copy(uint32_t to, uint32_t to_pitch, uint32_t from, uint32_t from_pitch, int width, int height) {
    uint32_t start = begin();
    if (to_pitch <= BLIT_LONGEST && from_pitch <= BLIT_LONGEST) {
        blit(to, to_pitch, from, from_pitch, &(struct gpu_rect){ 0, 0, width, height });
        return blits_done(start);
    }
    for (int y = 0; y < height; y++) {              /* it does not know such long rows */
        if (y && y % GFX_MAX_PARTS == 0) {
            if (!blits_done(start)) return false;
            start = begin();
        }
        blit(to + (uint32_t)y * to_pitch, PITCH_STEP, from + (uint32_t)y * from_pitch, PITCH_STEP,
             &(struct gpu_rect){ 0, 0, width, 1 });
    }
    return blits_done(start);
}

static bool inside(const struct gpu_rect *a, const struct gpu_rect *b) {
    return a->x >= b->x && a->y >= b->y && a->x + a->w <= b->x + b->w && a->y + a->h <= b->y + b->h;
}

static void copy_by_cpu(int frame, const struct gpu_rect *r) {
    for (int y = r->y; y < r->y + r->h; y++) {
        uint32_t *to = card.frames[frame] + (size_t)y * (card.pitch / 4) + r->x;
        memcpy(to, card.picture + (size_t)y * (size_t)card.width + r->x, (size_t)r->w * 4);
        write_back(to, (uint64_t)r->w * 4);
    }
}

/* Bring a frame up to date: these parts, and those that only the other one got. They come from the
   desktop's picture, or from what the 3D engine drew (`drawn`). False if the card was switched off, or
   if there is only the CPU for what was drawn: it has no way to that. */
static bool fill(int frame, const struct gpu_rect *parts, int count, bool drawn) {
    const struct gpu_rect *todo[2 * GFX_MAX_PARTS];
    int n = 0;
    for (int i = 0; i < card.last_count; i++) {
        bool again = false;
        for (int k = 0; k < count && !again; k++) again = inside(&card.last[i], &parts[k]);
        if (!again) todo[n++] = &card.last[i];
    }
    for (int i = 0; i < count; i++) todo[n++] = &parts[i];
    if (card.blits) {
        uint32_t from = begin();
        for (int i = 0; i < n; i++) {
            if (drawn) blit(AT_FRAME(frame), card.pitch, INTEL_CANVAS, card.pitch, todo[i]);
            else blit(AT_FRAME(frame), card.pitch, AT_PICTURE, (uint32_t)card.width * 4, todo[i]);
        }
        if (blits_done(from)) return true;
        if (!__atomic_load_n(&card.on, __ATOMIC_ACQUIRE)) return false;
        kprintf_error("intel-gpu: the CPU copies from now on\n");
        card.blits = card.gpu.draws = false;        /* nothing is drawn without it */
        engine_off(&card.blitter);
    }
    if (drawn) return false;
    for (int i = 0; i < n; i++) copy_by_cpu(frame, todo[i]);
    return __atomic_load_n(&card.on, __ATOMIC_ACQUIRE);
}

/* Does it copy, and does it see what is only in the CPU's cache? With no picture yet. */
static bool blitter_works(void) {
    enum { W = 64, H = 4 };
    uint32_t *from = card.frames[0], *to = card.frames[1], step = card.pitch / 4;
    uint64_t bytes = (uint64_t)H * card.pitch;
    memset(to, 0, bytes);
    write_back(to, bytes);
    map(AT_PICTURE, card.frames_phys[0], align_up(bytes) / PAGE_SIZE, GTT_SNOOP, 0);
    for (uint32_t i = 0; i < H * step; i++) from[i] = 0x01020304 * (i + 1);
    uint32_t start = begin();
    blit(AT_FRAME(1), card.pitch, AT_PICTURE, card.pitch, &(struct gpu_rect){ 1, 1, W, H - 1 });
    bool ok = blits_done(start);
    map(AT_PICTURE, 0, align_up(bytes) / PAGE_SIZE, 0, 0);
    write_back(from, bytes);                        /* or it lands on the frame later */
    write_back(to, bytes);
    for (uint32_t y = 0; ok && y < H; y++) {
        for (uint32_t x = 0; ok && x < W + 2; x++) {
            bool copied = y >= 1 && x >= 1 && x <= W;
            ok = to[y * step + x] == (copied ? from[y * step + x] : 0);
        }
    }
    return ok;
}

/* Does the 3D engine draw? The same way: frame 0 is where the pixels of its pictures come from. */
static bool render_works(void) {
    uint64_t pages = align_up((uint64_t)card.pitch * DRAWING_TRIAL_SIZE) / PAGE_SIZE;
    if (!engine_on(&card.render) || !intel_render_start(card.width, card.height, card.pitch, AT_PICTURE)) return false;
    map(AT_PICTURE, card.frames_phys[0], pages, GTT_SNOOP, 0);
    bool ok = intel_render_trial(card.frames[0]);
    map(AT_PICTURE, 0, pages, 0, 0);
    write_back(card.frames[0], pages * PAGE_SIZE);
    return ok;
}

/* A whole frame as the display engine will read it, against the desktop's picture. What is
   wrong goes to the log, for the report from a real PC. */
static bool same(int frame) {
    int wrong = 0, first_x = 0, first_y = 0, last_y = 0;
    write_back(card.frames[frame], (uint64_t)card.pitch * (uint64_t)card.height);
    for (int y = 0; y < card.height; y++) {
        const uint32_t *is = card.frames[frame] + (size_t)y * (card.pitch / 4);
        const uint32_t *should = card.picture + (size_t)y * (size_t)card.width;
        for (int x = 0; x < card.width; x++) {
            if (is[x] == should[x]) continue;
            if (wrong++ == 0) {
                first_x = x;
                first_y = y;
            }
            last_y = y;
        }
    }
    if (wrong == 0) return true;
    kprintf_error("intel-gpu: the blitter copied %d pixels wrong, in rows %d to %d, first %d, %d: 0x%x, not 0x%x\n",
                  wrong, first_y, last_y, first_x, first_y,
                  card.frames[frame][(size_t)first_y * (card.pitch / 4) + (size_t)first_x],
                  card.picture[(size_t)first_y * (size_t)card.width + (size_t)first_x]);
    return false;
}

/* ---- The display engine, with card.lock held ---------------------------------------- */

static void plane(const struct plane *p) {
    wr(of_pipe(DSPSTRIDE), p->stride);
    wr(of_pipe(DSPLINOFF), p->offset);
    wr(of_pipe(DSPTILEOFF), p->tiles);
    wr(of_pipe(DSPCNTR), p->control);
    wr(of_pipe(DSPSURF), p->surface);
    (void)rd(of_pipe(DSPSURF));
}

static void plane_ours(bool visible) {
    struct plane ours = { .control = visible ? card.firmware.control : card.firmware.control & ~ENABLE,
                          .stride = card.pitch, .surface = AT_FRAME(card.front) };
    plane(&ours);
    card.flipped = rd(of_pipe(PIPEFRAME));
}

static void cursor(uint32_t control) {
    wr(of_cursor(CURCNTR), control);
    wr(of_cursor(CURPOS), card.cursor_at);
    wr(of_cursor(CURBASE), AT_POINTER);           /* now they count */
}

/* The panel's light, if this pipe has one: without it a black picture still glows. */
static void light(bool on) {
    if (!(rd(of_light(PWM_CTL2)) & ENABLE)) return;
    wr(of_light(PWM_CTL), on ? card.firmware.light : card.firmware.light & 0xFFFF0000);
}

/* Which pipe shows the firmware's framebuffer, and how. NULL, or why we leave it alone. */
static const char *look(void) {
    int found = 0;
    for (int pipe = 0; pipe < 2; pipe++) {
        card.pipe = pipe;
        if ((rd(of_pipe(PIPECONF)) & ENABLE) && (rd(of_pipe(DSPCNTR)) & ENABLE)) found |= 1 << pipe;
    }
    if (found == 0) return "no screen is on";
    if (found == 3) return "two screens are on";
    card.pipe = found >> 1;
    uint32_t size = rd(of_pipe(PIPESRC));
    card.width = (int)(size >> 16 & 0xFFFF) + 1;
    card.height = (int)(size & 0xFFFF) + 1;
    card.firmware = (struct plane){
        .control = rd(of_pipe(DSPCNTR)), .offset = rd(of_pipe(DSPLINOFF)), .stride = rd(of_pipe(DSPSTRIDE)),
        .surface = rd(of_pipe(DSPSURF)), .tiles = rd(of_pipe(DSPTILEOFF)), .ddl = rd(of_ddl()),
        .light = rd(of_light(PWM_CTL)),
    };
    uint32_t format = card.firmware.control & DSP_FORMAT;
    if (format != DSP_BGRX && format != DSP_BGRA) return "the screen has another pixel format";
    if (card.firmware.control & (DSP_TILED | DSP_ROTATED)) return "the framebuffer has another layout";
    if (card.width < SMALLEST_W || card.height < SMALLEST_H) return "the screen is too small";
    if (card.width > LARGEST || card.height > LARGEST) return "the screen is too large";
    if (card.firmware.surface >= BASE) return "the framebuffer is where our pictures go";
    return NULL;
}

/* ---- For gfx.c -------------------------------------------------------------------- */

static void awake(bool on) {
    wr(FORCEWAKE_RENDER, on ? SET(1u) : CLEAR(1u));
    wr(FORCEWAKE_MEDIA, on ? SET(1u) : CLEAR(1u));
    (void)rd(FORCEWAKE_MEDIA + 4);
}

static bool wake(void) {
    awake(false);                                   /* who asks twice gets no second answer */
    bool ok = becomes(FORCEWAKE_RENDER + 4, 1, 0, WAKE_US) && becomes(FORCEWAKE_MEDIA + 4, 1, 0, WAKE_US);
    awake(true);
    return ok && becomes(FORCEWAKE_RENDER + 4, 1, 1, WAKE_US) && becomes(FORCEWAKE_MEDIA + 4, 1, 1, WAKE_US);
}

/* Everything as the firmware left it. Takes no lock. The display engine still reads our
   frame until the next refresh: it stays mapped, and stays ours. */
static void give_back(void) {
    if (card.shows) {
        cursor(0);
        plane(&card.firmware);
        wr(of_ddl(), card.firmware.ddl);
        if (card.dark) light(true);
    }
    card.shows = card.dark = false;
    const struct engine *engines[] = { &card.blitter, &card.render };
    for (int i = 0; i < 2; i++) {
        if (!engine_off(engines[i])) kprintf_error("intel-gpu: the %s could not be reset\n", engines[i]->name);
    }
    awake(false);
}

static void igpu_stop(struct gpu *g) {
    (void)g;
    lock_acquire(&card.lock);
    uint64_t picture = card.picture_phys;
    card.picture_phys = 0;
    if (card.on) {
        __atomic_store_n(&card.on, false, __ATOMIC_RELEASE);
        give_back();
        if (picture) map(AT_PICTURE, 0, align_up(card.picture_bytes) / PAGE_SIZE, 0, 0);
    }
    lock_release(&card.lock);
    if (picture) {
        dma_forbid(card.device->guard, picture, card.picture_bytes);
        dma_flush(card.device->guard);
    }
}

static void igpu_halt(struct gpu *g) {
    (void)g;
    if (card.on) give_back();
}

static bool make_frames(void) {
    card.pitch = ((uint32_t)card.width * 4 + PITCH_STEP - 1) & ~(PITCH_STEP - 1u);
    uint64_t pages = align_up((uint64_t)card.pitch * (uint64_t)card.height) / PAGE_SIZE;
    if (card.frames[1]) return pages <= card.frame_pages;
    for (int i = 0; i < 2; i++) {
        card.frames[i] = dma_alloc(card.device->guard, pages, PAGE_SIZE, &card.frames_phys[i]);
        if (card.frames[i] == NULL) return false;
        write_back(card.frames[i], pages * PAGE_SIZE);      /* or its zeros land on a frame later */
        map(AT_FRAME(i), card.frames_phys[i], pages, GTT_WRITE, SPARE_PAGES);
    }
    card.frame_pages = pages;
    return true;
}

static bool igpu_start(struct gpu *g, int *width, int *height) {
    igpu_stop(g);
    mutex_lock(&card.commands);
    const char *why = look();
    if (why == NULL && !make_frames()) why = "there is no memory for its pictures";
    if (why == NULL && !wake()) {
        why = "it does not wake up";
        awake(false);
    }
    if (why == NULL) {
        card.blits = engine_on(&card.blitter);
        lock_acquire(&card.lock);
        card.cursor = card.cursor_at = 0;
        __atomic_store_n(&card.on, true, __ATOMIC_RELEASE);
        lock_release(&card.lock);
        if (card.blits && !blitter_works()) card.blits = false;
        if (!card.blits) kprintf_error("intel-gpu: the blitter does not work: the CPU copies\n");
        g->draws = card.blits && render_works();
        if (card.blits && !g->draws) {
            kprintf_error("intel-gpu: the 3D engine does not work: the CPU draws\n");
            engine_off(&card.render);
        }
        *width = card.width;
        *height = card.height;
    } else {
        kprintf("intel-gpu: not used: %s\n", why);
    }
    mutex_unlock(&card.commands);
    return why == NULL;
}

static bool igpu_show(struct gpu *g, uint64_t phys, int width, int height, const uint32_t *pointer) {
    uint64_t bytes = (uint64_t)width * (uint64_t)height * 4;
    if (width != card.width || height != card.height) return false;
    if (!dma_allow(card.device->guard, phys, bytes, false)) return false;
    mutex_lock(&card.commands);
    lock_acquire(&card.lock);
    bool ok = card.on && card.picture_phys == 0;
    if (ok) {
        card.picture_phys = phys;                   /* from here on `stop` takes it back */
        card.picture_bytes = bytes;
        map(AT_PICTURE, phys, align_up(bytes) / PAGE_SIZE, GTT_SNOOP, 0);
    }
    lock_release(&card.lock);
    if (!ok) {
        dma_forbid(card.device->guard, phys, bytes);
        dma_flush(card.device->guard);
        mutex_unlock(&card.commands);
        return false;
    }
    card.picture = phys_to_virt(phys);
    memcpy(card.pointer, pointer, GPU_POINTER * GPU_POINTER * 4);
    write_back(card.pointer, GPU_POINTER * GPU_POINTER * 4);
    card.last_count = 0;
    card.front = 0;
    struct gpu_rect all = { 0, 0, width, height };
    ok = fill(0, &all, 1, false);
    if (ok && card.blits && !same(0)) {             /* nobody draws yet, so it has to be */
        kprintf_error("intel-gpu: the CPU copies from now on\n");
        card.blits = g->draws = false;
        ok = fill(0, &all, 1, false);
    }
    card.last[0] = all;
    card.last_count = 1;
    lock_acquire(&card.lock);
    ok = ok && card.on;
    if (ok) {
        card.shows = true;
        wr(of_ddl(), (card.firmware.ddl & 0x00FFFFFF) | DDL_CURSOR);
        plane_ours(true);
        cursor(card.cursor);
        wr(of_pipe(PIPESTAT), 1u << 31);            /* from here on */
    }
    lock_release(&card.lock);
    if (ok) {                                       /* for the report from a PC where it does not look right */
        thread_sleep(50);
        const struct plane *f = &card.firmware;
        klog(LOG_DEBUG, "intel-gpu", "firmware: plane 0x%x, stride %u, surface 0x%x, offset 0x%x, tiles 0x%x, fetch 0x%x",
             f->control, f->stride, f->surface, f->offset, f->tiles, f->ddl);
        klog(LOG_DEBUG, "intel-gpu", "ours: plane 0x%x, stride %u, surface 0x%x, reads 0x%x, picture %u, status 0x%x",
             rd(of_pipe(DSPCNTR)), rd(of_pipe(DSPSTRIDE)), rd(of_pipe(DSPSURF)), rd(of_pipe(DSPSURFLIVE)),
             rd(of_pipe(PIPEFRAME)), rd(of_pipe(PIPESTAT)));
        klog(LOG_DEBUG, "intel-gpu", "memory: frames at %p and %p, picture at %p; fifo 0x%x, self-refresh 0x%x",
             (void *)card.frames_phys[0], (void *)card.frames_phys[1], (void *)phys, rd(DSPARB), rd(FW_BLC_SELF));
    }
    mutex_unlock(&card.commands);
    if (!ok) igpu_stop(g);
    return ok;
}

/* Until the other frame does not show any more. */
static bool flip_done(void) {
    uint64_t end = tsc_now() + FRAME_MS * tsc_per_ms;
    for (;;) {
        bool late = tsc_now() >= end;
        if (rd(of_pipe(PIPEFRAME)) != card.flipped) return true;
        if (late) break;
        thread_sleep_ns(500000);
    }
    kprintf_error("intel-gpu: the screen shows no new pictures\n");
    return false;
}

/* The other frame, with these parts new, shows from the next refresh on. card.commands is held. */
static bool next_frame(const struct gpu_rect *parts, int count, bool drawn) {
    int next = 1 - card.front;
    bool ok = __atomic_load_n(&card.on, __ATOMIC_ACQUIRE) && card.picture && flip_done() && fill(next, parts, count, drawn);
    if (!ok) return false;
    memcpy(card.last, parts, (size_t)count * sizeof(parts[0]));
    card.last_count = count;
    card.front = next;
    lock_acquire(&card.lock);
    ok = card.on && card.shows;
    if (ok) {
        wr(of_pipe(DSPSURF), AT_FRAME(next));
        /* Read after that: if a refresh came in between, we only wait for one more. */
        (void)rd(of_pipe(DSPSURF));
        card.flipped = rd(of_pipe(PIPEFRAME));
    }
    lock_release(&card.lock);
    return ok;
}

static bool igpu_update(struct gpu *g, const struct gpu_rect *parts, int count) {
    (void)g;
    if (count > GFX_MAX_PARTS) return false;
    mutex_lock(&card.commands);
    bool ok = next_frame(parts, count, false);
    mutex_unlock(&card.commands);
    return ok;
}

static bool igpu_draw(struct gpu *g, const struct display_draw *commands, int count) {
    struct gpu_rect parts[GFX_MAX_PARTS];
    int n = 0, drawings = count;
    while (drawings > 0 && commands[drawings - 1].what == DRAW_SHOW) drawings--;
    for (int i = drawings; i < count; i++) {
        struct gpu_rect r = { commands[i].x, commands[i].y, commands[i].width, commands[i].height };
        if (n < GFX_MAX_PARTS) {
            parts[n++] = r;
            continue;
        }
        struct gpu_rect *last = &parts[n - 1];      /* too many: the last one takes in the others */
        int right = last->x + last->w > r.x + r.w ? last->x + last->w : r.x + r.w;
        int bottom = last->y + last->h > r.y + r.h ? last->y + last->h : r.y + r.h;
        last->x = last->x < r.x ? last->x : r.x;
        last->y = last->y < r.y ? last->y : r.y;
        last->w = right - last->x;
        last->h = bottom - last->y;
    }
    mutex_lock(&card.commands);
    bool ok = __atomic_load_n(&card.on, __ATOMIC_ACQUIRE) && card.picture && g->draws;
    if (ok && !intel_render(commands, drawings)) {
        ok = false;
        if (__atomic_load_n(&card.on, __ATOMIC_ACQUIRE)) {
            kprintf_error("intel-gpu: the CPU draws from now on\n");
            g->draws = false;
            engine_off(&card.render);
        }
    }
    if (ok && n) ok = next_frame(parts, n, true);
    mutex_unlock(&card.commands);
    return ok;
}

static bool igpu_blank(struct gpu *g, bool on) {
    (void)g;
    mutex_lock(&card.commands);
    lock_acquire(&card.lock);
    bool ok = card.on && card.shows;
    if (ok) {
        card.dark = on;
        cursor(on ? 0 : card.cursor);
        plane_ours(!on);
        light(!on);
    }
    lock_release(&card.lock);
    mutex_unlock(&card.commands);
    return ok;
}

static uint32_t position(int at) {                  /* sign and size, not two's complement */
    return at < 0 ? 0x8000u | ((uint32_t)-at & 0x7FFF) : (uint32_t)at & 0x7FFF;
}

static void igpu_pointer(struct gpu *g, int x, int y, bool visible) {
    (void)g;
    lock_acquire(&card.lock);
    card.cursor_at = position(y) << 16 | position(x);
    card.cursor = visible ? CUR_64_ARGB | (card.firmware.control & DSP_GAMMA ? CUR_GAMMA : 0) : 0;
    if (card.on && card.shows && !card.dark) cursor(card.cursor);
    lock_release(&card.lock);
}

static const struct gpu_ops ops = {
    .start = igpu_start, .show = igpu_show, .update = igpu_update, .draw = igpu_draw, .pointer = igpu_pointer,
    .blank = igpu_blank, .stop = igpu_stop, .halt = igpu_halt,
};

/* ---- The driver ------------------------------------------------------------------- */

static bool make_ring(struct engine *e, uint32_t pages) {
    uint64_t ring_phys, status_phys;
    e->words = pages * PAGE_SIZE / 4;
    e->ring = dma_alloc(card.device->guard, pages, PAGE_SIZE, &ring_phys);
    e->status = dma_alloc(card.device->guard, 1, PAGE_SIZE, &status_phys);
    if (!e->ring || !e->status) return false;
    write_back(e->ring, pages * PAGE_SIZE);
    write_back(e->status, PAGE_SIZE);
    map(e->ring_at, ring_phys, pages, 0, 0);
    map(e->status_at, status_phys, 1, GTT_WRITE | GTT_SNOOP, 0);
    return true;
}

static bool setup(struct device *d) {
    uint64_t gtt_bytes = (pci_read32(d->pci.bus, d->pci.device, d->pci.function, GGC) >> 8 & 3) * MEGABYTE;
    if (gtt_bytes == 0 || gtt_bytes > GTT) return false;           /* 1 MiB has entries for 1 GiB */
    card.registers = device_map_bar(d, 0, 0, GTT);
    card.gtt = device_map_bar(d, 0, GTT + BASE / PAGE_SIZE * 4, OURS / PAGE_SIZE * 4);
    if (card.registers == NULL || card.gtt == NULL) return false;
    device_enable(d);
    uint64_t pointer_pages = GPU_POINTER * GPU_POINTER * 4 / PAGE_SIZE, pointer_phys;
    card.pointer = dma_alloc(d->guard, pointer_pages, PAGE_SIZE, &pointer_phys);
    if (card.pointer == NULL) return false;
    map(AT_POINTER, pointer_phys, pointer_pages, 0, 0);
    card.blitter = (struct engine){ .name = "blitter", .registers = 0x22000, .status_page = BLT_HWS_PGA, .reset = 1u << 3,
                                    .ring_at = AT_RING, .status_at = AT_STATUS };
    card.render = (struct engine){ .name = "3D engine", .registers = 0x2000, .status_page = RENDER_HWS_PGA, .reset = 1u << 1,
                                   .ring_at = AT_RENDER_RING, .status_at = INTEL_STATUS };
    if (!make_ring(&card.blitter, BLIT_RING_PAGES) || !make_ring(&card.render, RENDER_RING_PAGES)) return false;
    if (!intel_render_setup(d->guard)) return false;
    int width, height;
    if (!igpu_start(&card.gpu, &width, &height)) return false;
    const char *with = card.gpu.draws ? "with 3D" : card.blits ? "with the blitter" : "without the blitter";
    igpu_stop(&card.gpu);
    kprintf("intel-gpu: Bay Trail graphics, %d x %d pixels on pipe %c, %s\n", width, height, 'A' + card.pipe, with);
    card.gpu.model = "Intel Bay Trail";
    card.gpu.ops = &ops;
    return gpu_add(&card.gpu);
}

static int probe(struct device *d) {
    if (card.device) return -ENOSPC;
    if (!gfx_screen_is_in(pci_bar_address(&d->pci, 2), pci_bar_size(&d->pci, 2))) return -ENODEV;
    card.device = d;
    if (setup(d)) return 0;
    if (card.gtt) map(BASE, 0, OURS / PAGE_SIZE, 0, 0);    /* it reaches nothing of ours */
    card.frames[0] = card.frames[1] = NULL;
    intel_render_gone();
    card.device = NULL;
    device_quiet(d);
    return -EIO;
}

static void lost(struct device *d) {
    (void)d;
    igpu_stop(&card.gpu);
    gpu_lost(&card.gpu);
}

static const struct driver_match matches[] = {
    MATCH_ID(0x8086, 0x0F30), MATCH_ID(0x8086, 0x0F31), MATCH_ID(0x8086, 0x0F32), MATCH_ID(0x8086, 0x0F33),
    { 0 },
};

const struct driver intel_gpu_driver = {
    .name = "intel-gpu", .class = DRIVER_DISPLAY,
    .needs = DRIVER_REGISTERS | DRIVER_DMA | DRIVER_SCREEN,
    .matches = matches, .probe = probe, .lost = lost,
};
