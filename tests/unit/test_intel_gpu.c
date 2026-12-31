/* The driver for Intel's Bay Trail graphics (kernel/drivers/graphics/intel_gpu.c). QEMU has no such card, so
   this file is one, as far as the driver uses it: registers, the card's own page table,
   a blitter that carries out its ring, and a display engine that reads the picture it
   was told to show. It checks what a real card would only answer with a hang or a black
   screen: that every command and address is one that it may be given. Its 3D engine is in intel_3d.c. */
#include "unit.h"
#include "kernel_stubs.h"
#include "devguard.h"
#include "gfx.h"
#include "gpu.h"
#include "intel_3d.h"
#include "intel_gpu.h"
#include "intel_render.h"
#include "memory.h"
#include "string.h"
#include "thread.h"

#define W 1040                          /* so that its rows are not a multiple of 64 bytes */
#define H 768
#define PITCH 4160
#define DISPLAY 0x180000
#define BASE 0x4000000u
#define PICTURE ((197 - 64) * 256)      /* the entry of the desktop's picture */
#define SHOWN_END 0x10000000u           /* the display engine does not reach further */
#define ENTRIES ((INTEL_RENDER_END - BASE) / 4096)
#define FIRMWARE_CONTROL 0xD8000000u    /* on, gamma, BGRX */

static uint32_t registers[0x200000 / 4], entries[ENTRIES];
static uint32_t pending;                /* DSPSURF, until the next refresh */
static bool refreshes, hangs, render_hangs, sloppy, ignores_wake, no_reset;
static int resets, wrong, refresh_every, copies;
static struct gpu *added;
static struct device card;

static uint32_t *reg(uint32_t at) { return &registers[at / 4]; }

/* ---- The card ---- */

/* An address of the card's, as the page table has it. NULL counts as wrong. */
static uint32_t *memory(uint32_t address, bool write) {
    uint32_t entry = address >= BASE && (address - BASE) / 4096 < ENTRIES ? entries[(address - BASE) / 4096] : 0;
    if (!(entry & 1) || (write && !(entry & 2))) {
        wrong++;
        return NULL;
    }
    return (uint32_t *)(((uint64_t)(entry & 0xFF0) << 28 | (entry & 0xFFFFF000)) + address % 4096);
}

uint32_t *card_memory(uint32_t address, bool write) { return memory(address, write); }

/* The same for the blitter. It remembers the entries that it has used (its TLB) until a
   flush tells it to forget them, whatever the table says by then. */
static uint32_t remembered[ENTRIES];
static uint32_t *blitter_memory(uint32_t address, bool write) {
    uint32_t i = (address - BASE) / 4096;
    if (address < BASE || i >= ENTRIES) return memory(address, write);
    if (!(remembered[i] & 1)) remembered[i] = entries[i];
    uint32_t now = entries[i];
    entries[i] = remembered[i];
    uint32_t *at = memory(address, write);
    entries[i] = now;
    return at;
}

static void copy(const uint32_t *c) {
    uint32_t to_pitch = c[1] & 0xFFFF, x0 = c[2] & 0xFFFF, y0 = c[2] >> 16, x1 = c[3] & 0xFFFF, y1 = c[3] >> 16;
    CHECK_INT(c[1] >> 16, 0x03CC);
    CHECK(x1 > x0 && y1 > y0 && x1 <= 8192 && y1 <= 8192);
    CHECK_INT(c[5], c[2]);
    CHECK(to_pitch < 32768 && c[6] < 32768);
    copies++;
    for (uint32_t y = y0; y < y1; y++) {
        for (uint32_t x = x0; x < x1; x++) {
            uint32_t *to = blitter_memory(c[4] + y * to_pitch + x * 4, true), *from = blitter_memory(c[7] + y * c[6] + x * 4, false);
            if (to && from) *to = *from ^ (sloppy && y == 700);
        }
    }
}

static void blitter(void) {
    uint32_t start = *reg(0x22038), size = (*reg(0x2203C) & 0x1FF000) + 4096;
    if (hangs || !(*reg(0x2203C) & 1) || (*reg(0x2209C) & 0x100)) return;
    CHECK_INT(*reg(0x1300BC) & 1, 1);                   /* awake */
    CHECK_INT(*reg(0x22030) % 8, 0);
    while (*reg(0x22034) != *reg(0x22030)) {
        uint32_t c[8], head = *reg(0x22034), words = 1;
        for (uint32_t i = 0; i < 8; i++) {
            uint32_t *p = head + i * 4 < size ? blitter_memory(start + head + i * 4, false) : NULL;
            c[i] = p ? *p : 0;
        }
        if (c[0] >> 23 == 0x26) {
            words = 3;
            CHECK_INT(c[0] & 0x3F, 1);
            if (c[0] & 1u << 14) {
                CHECK(c[0] & 1u << 21);
                CHECK_INT(c[1] & 4, 4);
                uint32_t *number = blitter_memory(*reg(0x4280) + (c[1] & 0xFF8), true);
                if (number) *number = c[2];
                /* Only with such a write does the card look at this bit. */
                if (c[0] & 1u << 18) memset(remembered, 0, sizeof(remembered));
            }
        } else if (c[0] == 0x54F00006) {
            words = 8;
            copy(c);
        } else if (c[0] != 0) {
            wrong++;
            return;
        }
        *reg(0x22034) = (head + words * 4) % size;
    }
}

static void render_engine(void) {
    uint32_t start = *reg(0x2038), size = (*reg(0x203C) & 0x1FF000) + 4096;
    if (render_hangs || !(*reg(0x203C) & 1) || (*reg(0x209C) & 0x100)) return;
    CHECK_INT(*reg(0x1300B4) & 1, 1);                   /* awake */
    CHECK_INT(*reg(0x2030) % 8, 0);
    CHECK_INT(*reg(0x229C) & 0x2A00, 0x2800);           /* the GTT's addresses, which it forgets when told */
    CHECK_INT(*reg(0xE100) & 0x8008, 0x8008);
    while (*reg(0x2034) != *reg(0x2030)) {
        uint32_t words = engine_command(start, *reg(0x2034), size);
        if (words == 0) return;
        *reg(0x2034) = (*reg(0x2034) + words * 4) % size;
    }
}

static void refresh(void) {
    for (int pipe = 0; pipe < 2; pipe++) ++*reg(DISPLAY + 0x70040 + (uint32_t)pipe * 0x1000);
    *reg(DISPLAY + 0x701AC) = pending;
}

uint32_t simulated_read(uint32_t at) {
    static int reads;
    if (at == DISPLAY + 0x70040 && refreshes && ++reads % refresh_every == 0) refresh();
    if (at == 0x2209C) return registers[at / 4] | (hangs ? 0 : 1u << 9);
    if (at == 0x209C) return registers[at / 4] | (render_hangs ? 0 : 1u << 9);
    return *reg(at);
}

void simulated_write(uint32_t at, uint32_t value) {
    static const uint32_t masked[] = { 0x1300B0, 0x1300B8, 0x2209C, 0x2229C, 0x209C, 0x229C, 0x2090, 0xE100, 0xE4F4, 0x7000, 0x7004, 0x7008 };
    bool by_mask = false;
    for (unsigned i = 0; i < sizeof(masked) / 4; i++) by_mask = by_mask || masked[i] == at;
    if (by_mask) {
        *reg(at) = (*reg(at) & ~(value >> 16)) | (value & value >> 16);
        if (at < 0x140000 && at >= 0x130000 && !ignores_wake) *reg(at + 4) = *reg(at);
        return;
    }
    if (at == 0x941C) {
        resets++;
        if (!no_reset) {
            if (value & 8) hangs = false;
            if (value & 2) render_hangs = false;
        }
        engine_reset();
        *reg(at) = no_reset ? value : 0;
        return;
    }
    *reg(at) = value;
    if ((at == DISPLAY + 0x7019C || at == DISPLAY + 0x70084) && value >= SHOWN_END) wrong++;
    if (at == DISPLAY + 0x7019C) pending = value;
    if (at == 0x22030) blitter();
    if (at == 0x2030) render_engine();
}

void *simulated_bar(int n, uint64_t offset, uint64_t size) {
    CHECK_INT(n, 0);
    if (offset == 0) return size <= sizeof(registers) ? registers : NULL;
    CHECK_INT(offset, 0x200000 + BASE / 4096 * 4);
    return size <= sizeof(entries) ? entries : NULL;
}

uint32_t pci_read32(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    (void)bus; (void)device; (void)function;
    return offset == 0x50 ? 0x211 : 0;                  /* as on the PC this was written for */
}
uint64_t pci_bar_address(const struct pci_device *d, int n) { (void)d; return n == 2 ? 0xC0000000 : 0xD0000000; }
uint64_t pci_bar_size(const struct pci_device *d, int n) { (void)d; return n == 2 ? 0x10000000 : 0x400000; }
bool gfx_screen_is_in(uint64_t phys, uint64_t bytes) { return phys == 0xC0000000 && bytes == 0x10000000; }
bool gpu_add(struct gpu *g) { added = g; return true; }
void gpu_lost(struct gpu *g) { g->lost = true; }
void thread_sleep_ns(uint64_t ns) { (void)ns; }
void thread_sleep(uint64_t ms) { (void)ms; }

/* ---- Helpers ---- */

static _Alignas(4096) uint32_t picture[(W * H + 1023) / 1024 * 1024];
static const uint32_t arrow[GPU_POINTER * GPU_POINTER] = { 0xFF123456 };

/* What the monitor shows is the picture. */
static bool shown(void) {
    refresh();
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint32_t *p = memory(*reg(DISPLAY + 0x701AC) + y * PITCH + x * 4, false);
            if (p == NULL || *p != picture[y * W + x]) return false;
        }
    }
    return true;
}

static void draw(const struct gpu_rect *r) {
    for (int y = r->y; y < r->y + r->h; y++) {
        for (int x = r->x; x < r->x + r->w; x++) picture[y * W + x] = (uint32_t)unit_random();
    }
}

static int power_on(void) {
    memset(registers, 0, sizeof(registers));
    memset(entries, 0, sizeof(entries));
    hangs = render_hangs = ignores_wake = no_reset = false;
    engine_reset();
    refreshes = true;
    refresh_every = 3;
    wrong = resets = 0;
    added = NULL;
    *reg(DISPLAY + 0x70008) = 0xC0000000;
    *reg(DISPLAY + 0x6001C) = (W - 1) << 16 | (H - 1);
    *reg(DISPLAY + 0x70180) = FIRMWARE_CONTROL;
    *reg(DISPLAY + 0x70188) = 4224;
    *reg(DISPLAY + 0x70050) = 0x11223344;
    *reg(DISPLAY + 0x61250) = 0x80000000;
    *reg(DISPLAY + 0x61254) = 0x20001000;
    card = (struct device){ .pci = { .device = SIMULATED_GPU, .vendor_id = 0x8086, .device_id = 0x0F31 },
                            .driver = &intel_gpu_driver };
    card.guard = guard_add(&card.pci, "intel-gpu", true);
    CHECK(card.guard != NULL);
    return intel_gpu_driver.probe(&card);
}

static void check_firmware(void) {                      /* its screen is back, and the card is ours no more */
    CHECK_INT(*reg(DISPLAY + 0x7019C), 0);
    CHECK_INT(*reg(DISPLAY + 0x70180), FIRMWARE_CONTROL);
    CHECK_INT(*reg(DISPLAY + 0x70188), 4224);
    CHECK_INT(*reg(DISPLAY + 0x70050), 0x11223344);
    CHECK_INT(*reg(DISPLAY + 0x61254), 0x20001000);
    CHECK_INT(*reg(DISPLAY + 0x70080), 0);
    CHECK_INT(*reg(0x2203C), 0);
    CHECK_INT(*reg(0x203C), 0);
    CHECK_INT(*reg(0x1300B0) | *reg(0x1300B8), 0);
    CHECK_INT(entries[PICTURE], 0);                   /* the picture is out of its reach */
}

/* The probe keeps what it finds, so there is one card for all tests: this one goes first. */
static bool have_card(void) {
    static bool tried;
    if (!tried) {
        tried = true;
        CHECK_INT(power_on(), 0);
        CHECK(added != NULL);
        CHECK_INT(wrong, 0);
        CHECK_INT(engine_wrong, 0);
        CHECK(added && added->draws);
        check_firmware();
    }
    return added != NULL;
}

static void begin(void) {
    int width = 0, height = 0;
    CHECK(added->ops->start(added, &width, &height));
    CHECK_INT(width, W);
    CHECK_INT(height, H);
    CHECK_INT(*reg(DISPLAY + 0x7019C), 0);              /* still the firmware's screen */
    draw(&(struct gpu_rect){ 0, 0, W, H });
    CHECK(added->ops->show(added, (uint64_t)picture, W, H, arrow));
    CHECK(*reg(DISPLAY + 0x7019C) != 0);
    CHECK_INT(*reg(DISPLAY + 0x70188), PITCH);
    CHECK_INT(*reg(DISPLAY + 0x70180), FIRMWARE_CONTROL);
    CHECK_INT(*reg(DISPLAY + 0x70050), 0x82223344);
    CHECK(shown());
}

static void frames(int count) {
    for (int i = 0; i < count; i++) {
        struct gpu_rect parts[GFX_MAX_PARTS];
        int n = 1 + (int)(unit_random() % (i % 2 == 0 ? GFX_MAX_PARTS : 4));
        for (int k = 0; k < n; k++) {
            parts[k].x = (int)(unit_random() % W);
            parts[k].y = (int)(unit_random() % H);
            parts[k].w = 1 + (int)(unit_random() % (uint64_t)(W - parts[k].x)) / 8;
            parts[k].h = 1 + (int)(unit_random() % (uint64_t)(H - parts[k].y)) / 8;
            draw(&parts[k]);
        }
        uint32_t before = *reg(DISPLAY + 0x7019C);
        CHECK(added->ops->update(added, parts, n));
        CHECK(*reg(DISPLAY + 0x7019C) != before);       /* never draws in what shows */
        if (i % 4 == 0 || i == count - 1) CHECK(shown());
    }
}

/* ---- Tests ---- */

TEST(intel_gpu_frames) {
    if (!have_card()) return;
    begin();
    copies = 0;
    frames(80);                                         /* far more than one turn of the ring */
    CHECK(copies >= 80);                                /* by the blitter, not by the CPU */
    added->ops->stop(added);
    check_firmware();
    added->ops->stop(added);                            /* does no harm */
    CHECK(!added->ops->update(added, &(struct gpu_rect){ 0, 0, 1, 1 }, 1));
    begin();
    added->ops->halt(added);
    CHECK_INT(*reg(DISPLAY + 0x7019C), 0);
    added->ops->stop(added);
    CHECK_INT(wrong, 0);
    CHECK_INT(resets, 0);
}

TEST(intel_gpu_pointer) {
    if (!have_card()) return;
    begin();
    added->ops->pointer(added, 500, 300, true);
    CHECK_INT(*reg(DISPLAY + 0x70080), 0x04000027);
    CHECK_INT(*reg(DISPLAY + 0x70088), 300 << 16 | 500);
    uint32_t *p = memory(*reg(DISPLAY + 0x70084), false);
    CHECK(p && *p == 0xFF123456);
    added->ops->pointer(added, -5, -7, true);
    CHECK_INT(*reg(DISPLAY + 0x70088), 0x80078005);
    CHECK(added->ops->blank(added, true));
    CHECK_INT(*reg(DISPLAY + 0x70180), FIRMWARE_CONTROL & 0x7FFFFFFF);
    CHECK_INT(*reg(DISPLAY + 0x70080), 0);
    CHECK_INT(*reg(DISPLAY + 0x61254), 0x20000000);
    added->ops->pointer(added, 8, 9, true);
    CHECK_INT(*reg(DISPLAY + 0x70080), 0);              /* it is dark */
    CHECK(added->ops->blank(added, false));
    CHECK_INT(*reg(DISPLAY + 0x70080), 0x04000027);
    CHECK_INT(*reg(DISPLAY + 0x70088), 9 << 16 | 8);
    CHECK_INT(*reg(DISPLAY + 0x61254), 0x20001000);
    CHECK(shown());
    CHECK(added->ops->blank(added, true));
    added->ops->stop(added);                            /* while it is dark */
    check_firmware();
    CHECK_INT(wrong, 0);
}

TEST(intel_gpu_blitter_hangs) {
    if (!have_card()) return;
    begin();
    hangs = true;
    frames(3);                                          /* the CPU goes on */
    CHECK_INT(resets, 1);
    added->ops->stop(added);
    check_firmware();
    begin();                                            /* and it gets another chance */
    frames(3);
    CHECK_INT(resets, 1);
    hangs = no_reset = true;
    added->ops->stop(added);
    CHECK_INT(entries[PICTURE], 0);
    CHECK_INT(*reg(DISPLAY + 0x7019C), 0);
    hangs = no_reset = false;
    *reg(0x941C) = 0;
    resets = 0;
    CHECK_INT(wrong, 0);
}

TEST(intel_gpu_blitter_wrong) {
    if (!have_card()) return;
    sloppy = true;                                      /* only far down, so the short trial does not see it */
    begin();
    frames(3);
    added->ops->stop(added);
    sloppy = false;
    check_firmware();
    CHECK_INT(wrong, 0);
}

TEST(intel_gpu_refuses) {
    int width, height;
    if (!have_card()) return;
    const struct gpu_ops *ops = added->ops;
    *reg(DISPLAY + 0x71008) = *reg(DISPLAY + 0x71180) = 0x80000000;
    CHECK(!ops->start(added, &width, &height));         /* two screens */
    *reg(DISPLAY + 0x71008) = *reg(DISPLAY + 0x71180) = 0;
    *reg(DISPLAY + 0x70180) |= 1u << 10;
    CHECK(!ops->start(added, &width, &height));         /* tiles */
    *reg(DISPLAY + 0x70180) = FIRMWARE_CONTROL;
    ignores_wake = true;
    CHECK(!ops->start(added, &width, &height));
    ignores_wake = false;
    check_firmware();

    begin();
    refreshes = false;                                  /* the pipe stops */
    frames(0);
    struct gpu_rect all = { 0, 0, W, H };
    *reg(DISPLAY + 0x70040) = 7;
    ops->update(added, &all, 1);
    CHECK(!ops->update(added, &all, 1));
    ops->stop(added);
    refreshes = true;
    check_firmware();
    CHECK_INT(wrong, 0);
}

/* ---- Drawing ----------------------------------------------------------------------------- */

/* What the lists should give, by the same rules as user/desktop does it with the CPU. */
float floorf(float), sqrtf(float);
static uint32_t drawn[W * H], kept[W * H];
static struct { int w, h; uint32_t *pixels; } mine[DRAW_PICTURES + 1];

static uint32_t mix(uint32_t over, uint32_t under, float a) {
    uint32_t c = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        float f = (float)(over >> shift & 255) * a + (float)(under >> shift & 255) * (1 - a);
        c |= (uint32_t)(f + 0.5f) << shift;
    }
    return c;
}

static void glass_line(float (*cell)[3], int count, int apart) {
    static float line[600][3];
    for (int i = 0; i < count; i++) for (int k = 0; k < 3; k++) line[i][k] = cell[i * apart][k];
    for (int i = 0; i < count; i++) {
        int from = i < 3 ? 0 : i - 3, to = i + 3 < count ? i + 3 : count - 1;
        for (int k = 0; k < 3; k++) {
            float sum = 0;
            for (int j = from; j <= to; j++) sum += line[j][k];
            cell[i * apart][k] = floorf(sum / (float)(to - from + 1));
        }
    }
}

static void glass(const struct display_draw *d) {
    static float cells[300 * 200][3];
    int columns = (d->width + 3) / 4, rows = (d->height + 3) / 4;
    for (int i = 0; i < columns * rows; i++) {
        for (int k = 0; k < 3; k++) {
            float sum = 0;
            for (int j = 0; j < 16; j++) {              /* what is outside the glass or the screen: as its edge */
                int x = d->x + i % columns * 4 + j % 4, y = d->y + i / columns * 4 + j / 4;
                int right = d->x + d->width < W ? d->x + d->width : W, low = d->y + d->height < H ? d->y + d->height : H;
                x = x < 0 ? 0 : x >= right ? right - 1 : x;
                y = y < 0 ? 0 : y >= low ? low - 1 : y;
                x = x < d->x ? d->x : x;
                y = y < d->y ? d->y : y;
                sum += (float)(drawn[y * W + x] >> k * 8 & 255);
            }
            cells[i][k] = floorf(sum / 16);
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        for (int y = 0; y < rows; y++) glass_line(cells + y * columns, columns, 1);
        for (int x = 0; x < columns; x++) glass_line(cells + x, rows, columns);
    }
    for (int y = 0; y < d->height; y++) {
        for (int x = 0; x < d->width; x++) {
            if (d->x + x < 0 || d->y + y < 0 || d->x + x >= W || d->y + y >= H) continue;
            float u = (float)x / 4 - 0.125f + 0.0f, v = (float)y / 4 - 0.125f;      /* pixel centres */
            u = ((float)x + 0.5f) / 4 - 0.125f; v = ((float)y + 0.5f) / 4 - 0.125f;
            int cx = (int)u, cy = (int)v, nx = cx + 1 < columns ? cx + 1 : columns - 1, ny = cy + 1 < rows ? cy + 1 : rows - 1;
            uint32_t c = 0;
            for (int k = 0; k < 3; k++) {
                float a = cells[cy * columns + cx][k], b = cells[cy * columns + nx][k];
                float e = cells[ny * columns + cx][k], f = cells[ny * columns + nx][k];
                a += (b - a) * (u - (float)cx);
                e += (f - e) * (u - (float)cx);
                c |= (uint32_t)(a + (e - a) * (v - (float)cy) + 0.5f) << k * 8;
            }
            c = mix(d->colour, c, (float)(d->colour >> 24) / 255);
            float light = 1 - 2 * ((float)y + 0.5f) / (float)d->height;
            c = mix(d->light, c, light > 0 ? light * (float)(d->light >> 24) / 255 : 0);
            float radius = (float)d->radius, px = (float)x + 0.5f, py = (float)y + 0.5f;
            float ex = (float)d->width - px < px ? (float)d->width - px : px, ey = (float)d->height - py < py ? (float)d->height - py : py;
            ex = radius - ex > 0 ? radius - ex : 0;
            ey = radius - ey > 0 ? radius - ey : 0;
            float cover = radius - sqrtf(ex * ex + ey * ey) + 0.5f;
            uint32_t *to = &drawn[(d->y + y) * W + d->x + x];
            *to = mix(c, *to, cover < 0 ? 0 : cover > 1 ? 1 : cover);
        }
    }
}

static void expect(const struct display_draw *d) {
    for (int y = 0; y < d->height && d->what != DRAW_GLASS && d->what != DRAW_NEW; y++) {
        for (int x = 0; x < d->width; x++) {
            uint32_t *to = &drawn[(d->y + y) * W + d->x + x], *back = &kept[(d->y + y) * W + d->x + x];
            float a = (float)(d->colour >> 24) / 255;
            if (d->what == DRAW_FILL) *to = mix(d->colour, *to, a);
            if (d->what == DRAW_KEEP) *back = *to;
            if (d->what == DRAW_BACK) *to = mix(*back, *to, a);
            if (d->what == DRAW_PICTURE) {
                uint32_t p = mine[d->picture].pixels[(d->from_y + y) * mine[d->picture].w + d->from_x + x];
                *to = mix(p, *to, a * (float)(p >> 24) / 255);
            }
            if (d->what == DRAW_UPLOAD) {
                mine[d->picture].pixels[(d->y + y) * mine[d->picture].w + d->x + x] = picture[d->from + (uint32_t)y * d->pitch + (uint32_t)x];
            }
        }
    }
    if (d->what == DRAW_GLASS) glass(d);
}

/* On the monitor, at most so much of 255 away from that. */
static int apart(void) {
    int most = 0;
    refresh();
    for (uint32_t i = 0; i < W * H; i++) {
        uint32_t *p = memory(*reg(DISPLAY + 0x701AC) + i / W * PITCH + i % W * 4, false);
        for (int shift = 0; p && shift < 24; shift += 8) {
            int by = (int)(*p >> shift & 255) - (int)(drawn[i] >> shift & 255);
            most = by > most ? by : -by > most ? -by : most;
        }
    }
    return most;
}

static struct display_draw list[DISPLAY_DRAW_MAX];
static int listed;

static void say(struct display_draw d) {
    expect(&d);
    list[listed++] = d;
}

static bool show_list(void) {
    list[listed++] = (struct display_draw){ .what = DRAW_SHOW, .width = W, .height = H };
    int count = listed;
    listed = 0;
    return added->ops->draw(added, list, count);
}

static int number(int from, int to) { return from + (int)(unit_random() % (uint64_t)(to - from + 1)); }
static uint32_t colour(void) { return (uint32_t)unit_random(); }

static void part_of(struct display_draw *d, int w, int h, int largest) {
    d->width = number(1, w < largest ? w : largest);
    d->height = number(1, h < largest ? h : largest);
    d->x = number(0, w - d->width);
    d->y = number(0, h - d->height);
}

static void new_picture(uint32_t n, int w, int h) {
    list[listed++] = (struct display_draw){ .what = DRAW_NEW, .picture = n, .width = w, .height = h };
    mine[n].w = w;
    mine[n].h = h;
    mine[n].pixels = host_malloc((size_t)w * (size_t)h * 4);
    memset(mine[n].pixels, 0, (size_t)w * (size_t)h * 4);
}
static void free_picture(uint32_t n) {
    list[listed++] = (struct display_draw){ .what = DRAW_FREE, .picture = n };
    host_free(mine[n].pixels);
    mine[n].pixels = NULL;
}

static void start_drawing(void) {
    begin();
    listed = 0;
    for (int i = 1; i <= DRAW_PICTURES; i++) {
        host_free(mine[i].pixels);
        mine[i].pixels = NULL;
    }
    list[listed++] = (struct display_draw){ .what = DRAW_FORGET };
    say((struct display_draw){ .what = DRAW_FILL, .width = W, .height = H, .colour = 0xFF204060 });
    CHECK(show_list());
    CHECK(apart() <= 1);
}

TEST(intel_gpu_draws) {
    if (!have_card()) return;
    start_drawing();
    for (int turn = 0; turn < 12; turn++) {
        uint32_t used = 0;
        for (int i = 0; i < 14; i++) {
            struct display_draw d = { .what = DRAW_FILL, .colour = colour() };
            uint32_t n = (uint32_t)number(1, 5);
            switch (number(0, 6)) {
            case 0:
                if (mine[n].pixels) free_picture(n);
                else new_picture(n, number(1, 300), number(1, 200));
                break;
            case 1: case 2:
                if (!mine[n].pixels) new_picture(n, number(1, 300), number(1, 200));
                d = (struct display_draw){ .what = DRAW_UPLOAD, .picture = n };
                part_of(&d, mine[n].w, mine[n].h, 200);
                d.pitch = (uint32_t)(d.width + number(0, 5));
                d.from = used;
                used += d.pitch * (uint32_t)d.height;
                for (uint32_t k = d.from; k < used; k++) picture[k] = colour() | (turn % 2 ? 0xFF000000 : 0);
                say(d);
                d = (struct display_draw){ .what = DRAW_PICTURE, .picture = n, .colour = colour(), .width = number(1, mine[n].w), .height = number(1, mine[n].h) };
                d.from_x = number(0, mine[n].w - d.width);
                d.from_y = number(0, mine[n].h - d.height);
                d.x = number(0, W - d.width);
                d.y = number(0, H - d.height);
                say(d);
                break;
            case 3: part_of(&d, W, H, 200); say(d); break;
            case 4: part_of(&d, W, H, 200); d.what = DRAW_KEEP; say(d); break;
            case 5: d.what = DRAW_BACK; part_of(&d, W, H, 100); say((struct display_draw){ .what = DRAW_KEEP, .x = d.x, .y = d.y, .width = d.width, .height = d.height });
                    say((struct display_draw){ .what = DRAW_FILL, .x = d.x, .y = d.y, .width = d.width, .height = d.height, .colour = colour() }); say(d); break;
            case 6:
                d = (struct display_draw){ .what = DRAW_GLASS, .colour = colour(), .light = colour(), .width = number(24, 200), .height = number(24, 150) };
                d.x = number(1 - d.width, W - 1);
                d.y = number(1 - d.height, H - 1);
                d.radius = (uint32_t)number(0, 12);
                say(d);
                break;
            }
        }
        CHECK(show_list());
        int by = apart();
        CHECK(by <= 3);
        CHECK_INT(engine_wrong, 0);
        memcpy(drawn, drawn, 0);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {       /* or the differences add up */
            uint32_t *p = memory(*reg(DISPLAY + 0x701AC) + (uint32_t)y * PITCH + (uint32_t)x * 4, false);
            if (p) drawn[y * W + x] = *p & 0xFFFFFF;
        }
    }
    added->ops->stop(added);
    check_firmware();
    CHECK_INT(wrong, 0);
    CHECK_INT(resets, 0);
}

/* More than fits in the tables at once, and more than fits in one turn of the ring. */
TEST(intel_gpu_long_lists) {
    if (!have_card()) return;
    start_drawing();
    int before = engine_drawings;
    for (int turn = 0; turn < 4; turn++) {
        while (listed < DISPLAY_DRAW_MAX - 1) {
            struct display_draw d = { .what = DRAW_FILL, .colour = colour() | 0xFF000000 };
            part_of(&d, W, H, 12);
            say(d);
        }
        CHECK(show_list());
        CHECK_INT(apart(), 0);
    }
    CHECK_INT(engine_drawings - before, 4 * (DISPLAY_DRAW_MAX - 1));
    /* A picture with longer rows than the blitter knows. */
    new_picture(9, 8192, 70);
    memset(mine[9].pixels, 0xFF, 8192 * 70 * 4);
    for (int i = 0; i < 700; i++) picture[i] = 0xFF000000 | colour();
    say((struct display_draw){ .what = DRAW_UPLOAD, .picture = 9, .x = 8092, .width = 10, .height = 70, .pitch = 10 });
    say((struct display_draw){ .what = DRAW_PICTURE, .picture = 9, .x = 3, .y = 4, .width = 10, .height = 70, .from_x = 8092, .colour = 0xFF000000 });
    CHECK(show_list());
    CHECK_INT(apart(), 0);
    /* Then the CPU draws, and the same card shows it (gfx draw off). */
    draw(&(struct gpu_rect){ 0, 0, W, H });
    CHECK(added->ops->update(added, &(struct gpu_rect){ 0, 0, W, H }, 1));
    CHECK(shown());
    added->ops->stop(added);
    check_firmware();
    CHECK_INT(engine_wrong, 0);
    CHECK_INT(wrong, 0);
}

TEST(intel_gpu_3d_fails) {
    if (!have_card()) return;
    engine_sloppy = true;                               /* the trial sees it */
    begin();
    CHECK(!added->draws);
    frames(3);                                          /* all the rest goes on */
    added->ops->stop(added);
    engine_sloppy = false;
    check_firmware();
    start_drawing();                                    /* another chance; then it hangs */
    CHECK(added->draws);
    resets = 0;
    render_hangs = true;
    listed = 0;
    say((struct display_draw){ .what = DRAW_FILL, .width = 9, .height = 9, .colour = 0xFFFFFFFF });
    CHECK(!show_list());
    CHECK(!added->draws);
    CHECK_INT(resets, 1);
    draw(&(struct gpu_rect){ 0, 0, W, H });
    CHECK(added->ops->update(added, &(struct gpu_rect){ 0, 0, W, H }, 1));
    CHECK(shown());
    added->ops->stop(added);
    check_firmware();
    /* And the blitter: what was drawn cannot get to the screen without it. */
    start_drawing();
    hangs = true;
    say((struct display_draw){ .what = DRAW_FILL, .width = 9, .height = 9, .colour = 0xFFFFFFFF });
    CHECK(!show_list());
    CHECK(!added->draws);
    CHECK(added->ops->update(added, &(struct gpu_rect){ 0, 0, W, H }, 1));
    CHECK(shown());
    added->ops->stop(added);
    check_firmware();
    CHECK_INT(engine_wrong, 0);
    CHECK_INT(wrong, 0);
}
