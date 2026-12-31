/* The driver for Intel's Bay Trail graphics (kernel/drivers/graphics/intel_gpu.c). QEMU has no such card, so
   this file is one, as far as the driver uses it: registers, the card's own page table,
   a blitter that carries out its ring, and a display engine that reads the picture it
   was told to show. It checks what a real card would only answer with a hang or a black
   screen: that every command and address is one that it may be given. */
#include "unit.h"
#include "kernel_stubs.h"
#include "devguard.h"
#include "gfx.h"
#include "gpu.h"
#include "intel_gpu.h"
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
#define ENTRIES (198 * 256)
#define FIRMWARE_CONTROL 0xD8000000u    /* on, gamma, BGRX */

static uint32_t registers[0x200000 / 4], entries[ENTRIES];
static uint32_t pending;                /* DSPSURF, until the next refresh */
static bool refreshes, hangs, sloppy, ignores_wake, no_reset;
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
    CHECK(x1 > x0 && y1 > y0 && x1 <= W && y1 <= H);
    CHECK_INT(c[5], c[2]);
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

static void refresh(void) {
    for (int pipe = 0; pipe < 2; pipe++) ++*reg(DISPLAY + 0x70040 + (uint32_t)pipe * 0x1000);
    *reg(DISPLAY + 0x701AC) = pending;
}

uint32_t simulated_read(uint32_t at) {
    static int reads;
    if (at == DISPLAY + 0x70040 && refreshes && ++reads % refresh_every == 0) refresh();
    if (at == 0x2209C) return registers[at / 4] | (hangs ? 0 : 1u << 9);
    return *reg(at);
}

void simulated_write(uint32_t at, uint32_t value) {
    if (at == 0x1300B0 || at == 0x1300B8 || at == 0x2209C || at == 0x2229C) {
        *reg(at) = (*reg(at) & ~(value >> 16)) | (value & value >> 16);
        if (at < 0x140000 && at >= 0x130000 && !ignores_wake) *reg(at + 4) = *reg(at);
        return;
    }
    if (at == 0x941C) {
        resets++;
        if (!no_reset) hangs = false;
        *reg(at) = no_reset ? value : 0;
        return;
    }
    *reg(at) = value;
    if ((at == DISPLAY + 0x7019C || at == DISPLAY + 0x70084) && value >= SHOWN_END) wrong++;
    if (at == DISPLAY + 0x7019C) pending = value;
    if (at == 0x22030) blitter();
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
    hangs = ignores_wake = no_reset = false;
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
