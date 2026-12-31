#include "intel_gpu.h"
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

/* The graphics in Intel's Bay Trail processors (Gen7; "Valley View" in Linux). Three
   parts of it are used, each on its own:

   The display engine reads a picture from memory, again and again, and sends it to the
   monitor. There is one such "pipe" for each monitor. The firmware has set one up, with
   the panel, its clocks and its framebuffer; we leave all of that, and only tell its
   "plane" to read another picture. The new address counts from the next refresh on, so
   nobody sees half a frame. There are two pictures: while one shows, we fill the other.

   The cursor is a small picture that the same pipe draws over the plane.

   The blitter copies rectangles in memory. It takes commands from a ring.

   All three use addresses of the card's own (its GTT, a table with an entry for each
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
#define GDRST_BLT          (1u << 3)    /*   the blitter; 0 again when it is done */
#define BLT_HWS_PGA        0x4280       /* the page for MI_FLUSH_DW's numbers */
#define BLT_TAIL           0x22030
#define BLT_HEAD           0x22034
#define BLT_START          0x22038
#define BLT_CTL            0x2203C
#define BLT_IPEHR          0x22068      /* the command it is at */
#define BLT_ACTHD          0x22074      /* and where that is */
#define BLT_MI_MODE        0x2209C
#define BLT_MODE           0x2229C
#define RING_VALID         1u
#define MODE_IDLE          (1u << 9)
#define STOP_RING          (1u << 8)
#define PPGTT_ENABLE       (1u << 9)
/* Registers where each bit is written only if the bit 16 above it is set. */
#define SET(bits)          ((bits) << 16 | (bits))
#define CLEAR(bits)        ((bits) << 16)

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

#define RING_BYTES  (16 * PAGE_SIZE)
#define RING_WORDS  (RING_BYTES / 4)
#define NUMBER_AT   0x100                           /* the first ones in that page are the card's */
#define NOTHING_AT  0x140                           /* for a number that nobody reads */
#define MOST_WORDS  (4 + 2 * GFX_MAX_PARTS * BLIT_WORDS + 4)
_Static_assert(2 * MOST_WORDS < RING_WORDS, "a frame's commands fit, wherever the last ones ended");

#define SMALLEST_W  1024                            /* the desktop needs so much */
#define SMALLEST_H  768
#define LARGEST     4096
#define PITCH_STEP  64                              /* the plane's, in bytes */
#define ROOM        (65 * MEGABYTE)                 /* for one picture, of the card's addresses */
#define BASE        (64 * MEGABYTE)                 /* where ours begin */
#define SHOWN_END   (256 * MEGABYTE)                /* what the display engine reads is before this */
#define SPARE_PAGES 64                              /* the display engine reads ahead */
#define FRAME_MS    200                             /* a pipe that needs longer has stopped */
#define BLIT_MS     500
#define WAKE_US     5000
_Static_assert((uint64_t)LARGEST * LARGEST * 4 + SPARE_PAGES * PAGE_SIZE <= ROOM, "a picture fits");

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
    uint32_t *ring;
    uint64_t ring_phys;
    volatile uint32_t *status;
    uint32_t tail;                      /* in the ring, in words */
    uint32_t number;                    /* the last one the blitter was told to write */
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
#define OURS        (AT_PICTURE + ROOM - BASE)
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

/* ---- The blitter, with card.commands held ---------------------------------------- */

/* As far as stopping it goes. Never sleeps. False: it did not even let itself be reset. */
static bool blitter_off(void) {
    wr(BLT_MI_MODE, SET(STOP_RING));
    bool idle = becomes(BLT_MI_MODE, MODE_IDLE, MODE_IDLE, 1000);
    wr(BLT_HEAD, rd(BLT_TAIL));                     /* nothing left to do */
    wr(BLT_CTL, 0);
    wr(BLT_HEAD, 0);
    wr(BLT_TAIL, 0);
    if (idle) return true;
    wr(GDRST, GDRST_BLT);
    return becomes(GDRST, GDRST_BLT, 0, 5000);
}

static bool blitter_on(void) {
    if (!blitter_off()) return false;
    card.tail = 0;
    wr(BLT_HWS_PGA, AT_STATUS);
    (void)rd(BLT_HWS_PGA);
    wr(BLT_MODE, CLEAR(PPGTT_ENABLE));              /* the GTT's addresses, not a program's */
    wr(BLT_START, AT_RING);
    wr(BLT_HEAD, 0);
    wr(BLT_TAIL, 0);
    wr(BLT_CTL, (RING_BYTES - PAGE_SIZE) | RING_VALID);
    if (!becomes(BLT_CTL, RING_VALID, RING_VALID, 5000)) return false;
    wr(BLT_MI_MODE, CLEAR(STOP_RING));
    return true;
}

static void word(uint32_t value) { card.ring[card.tail++] = value; }

static void begin(void) {
    if (card.tail + MOST_WORDS > RING_WORDS) {      /* on from the beginning: it does nothing at zeros */
        uint32_t from = card.tail;
        while (card.tail < RING_WORDS) word(0);
        write_back(&card.ring[from], (RING_WORDS - from) * 4);
        card.tail = 0;
    }
    word(MI_FLUSH_DW | FLUSH_FORGET_TLB | FLUSH_WRITE_NUMBER);
    word(NOTHING_AT | FLUSH_USE_GTT);
    word(0);
    word(0);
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

/* Have it do what was put in the ring after word `from`, and wait. */
static bool finish(uint32_t from) {
    card.number++;
    word(MI_FLUSH_DW | FLUSH_WRITE_NUMBER);
    word(NUMBER_AT | FLUSH_USE_GTT);
    word(card.number);
    word(0);
    write_back(&card.ring[from], (card.tail - from) * 4);
    lock_acquire(&card.lock);
    bool on = card.on;
    if (on) wr(BLT_TAIL, card.tail * 4 % RING_BYTES);
    lock_release(&card.lock);
    uint64_t start = tsc_now(), end = start + BLIT_MS * tsc_per_ms;
    volatile uint32_t *number = &card.status[NUMBER_AT / 4];
    while (on) {
        uint64_t now = tsc_now();
        write_back(number, 4);
        if (*number == card.number) return true;
        if (now >= end) break;
        if (now - start < tsc_per_ms / 10) __asm__ volatile ("pause");
        else thread_sleep_ns(100000);
        on = __atomic_load_n(&card.on, __ATOMIC_ACQUIRE);
    }
    if (on) {
        kprintf_error("intel-gpu: the blitter hangs: command 0x%x at 0x%x, head 0x%x, tail 0x%x\n",
                      rd(BLT_IPEHR), rd(BLT_ACTHD), rd(BLT_HEAD), rd(BLT_TAIL));
    }
    return false;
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

/* Bring a frame up to date: these parts, and those that only the other one got. False
   only if the card was switched off. */
static bool fill(int frame, const struct gpu_rect *parts, int count) {
    const struct gpu_rect *todo[2 * GFX_MAX_PARTS];
    int n = 0;
    for (int i = 0; i < card.last_count; i++) {
        bool again = false;
        for (int k = 0; k < count && !again; k++) again = inside(&card.last[i], &parts[k]);
        if (!again) todo[n++] = &card.last[i];
    }
    for (int i = 0; i < count; i++) todo[n++] = &parts[i];
    if (card.blits) {
        begin();
        uint32_t from = card.tail - 4;
        for (int i = 0; i < n; i++) {
            blit(AT_FRAME(frame), card.pitch, AT_PICTURE, (uint32_t)card.width * 4, todo[i]);
        }
        if (finish(from)) return true;
        if (!__atomic_load_n(&card.on, __ATOMIC_ACQUIRE)) return false;
        kprintf_error("intel-gpu: the CPU copies from now on\n");
        card.blits = false;
        blitter_off();
    }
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
    begin();
    uint32_t start = card.tail - 4;
    blit(AT_FRAME(1), card.pitch, AT_PICTURE, card.pitch, &(struct gpu_rect){ 1, 1, W, H - 1 });
    bool ok = finish(start);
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
    if (!blitter_off()) kprintf_error("intel-gpu: the blitter could not be reset\n");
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
        card.blits = blitter_on();
        lock_acquire(&card.lock);
        card.cursor = card.cursor_at = 0;
        __atomic_store_n(&card.on, true, __ATOMIC_RELEASE);
        lock_release(&card.lock);
        if (card.blits && !blitter_works()) card.blits = false;
        if (!card.blits) kprintf_error("intel-gpu: the blitter does not work: the CPU copies\n");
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
    ok = fill(0, &all, 1);
    if (ok && card.blits && !same(0)) {             /* nobody draws yet, so it has to be */
        kprintf_error("intel-gpu: the CPU copies from now on\n");
        card.blits = false;
        ok = fill(0, &all, 1);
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

static bool igpu_update(struct gpu *g, const struct gpu_rect *parts, int count) {
    (void)g;
    if (count > GFX_MAX_PARTS) return false;
    mutex_lock(&card.commands);
    int next = 1 - card.front;
    bool ok = __atomic_load_n(&card.on, __ATOMIC_ACQUIRE) && card.picture && flip_done() && fill(next, parts, count);
    if (ok) {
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
    }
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
    .start = igpu_start, .show = igpu_show, .update = igpu_update, .pointer = igpu_pointer,
    .blank = igpu_blank, .stop = igpu_stop, .halt = igpu_halt,
};

/* ---- The driver ------------------------------------------------------------------- */

static bool setup(struct device *d) {
    uint64_t gtt_bytes = (pci_read32(d->pci.bus, d->pci.device, d->pci.function, GGC) >> 8 & 3) * MEGABYTE;
    if (gtt_bytes == 0 || gtt_bytes > GTT) return false;           /* 1 MiB has entries for 1 GiB */
    card.registers = device_map_bar(d, 0, 0, GTT);
    card.gtt = device_map_bar(d, 0, GTT + BASE / PAGE_SIZE * 4, OURS / PAGE_SIZE * 4);
    if (card.registers == NULL || card.gtt == NULL) return false;
    device_enable(d);
    uint64_t pointer_pages = GPU_POINTER * GPU_POINTER * 4 / PAGE_SIZE, pointer_phys, status_phys;
    card.pointer = dma_alloc(d->guard, pointer_pages, PAGE_SIZE, &pointer_phys);
    card.ring = dma_alloc(d->guard, RING_BYTES / PAGE_SIZE, PAGE_SIZE, &card.ring_phys);
    card.status = dma_alloc(d->guard, 1, PAGE_SIZE, &status_phys);
    if (!card.pointer || !card.ring || !card.status) return false;
    write_back(card.ring, RING_BYTES);
    write_back(card.status, PAGE_SIZE);
    map(AT_POINTER, pointer_phys, pointer_pages, 0, 0);
    map(AT_RING, card.ring_phys, RING_BYTES / PAGE_SIZE, 0, 0);
    map(AT_STATUS, status_phys, 1, GTT_WRITE | GTT_SNOOP, 0);
    int width, height;
    if (!igpu_start(&card.gpu, &width, &height)) return false;
    bool blits = card.blits;
    igpu_stop(&card.gpu);
    kprintf("intel-gpu: Bay Trail graphics, %d x %d pixels on pipe %c, %s\n", width, height, 'A' + card.pipe,
            blits ? "with the blitter" : "without the blitter");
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
