#include <stddef.h>
#include "hda.h"
#include "devguard.h"
#include "sound.h"
#include "memory.h"
#include "pci.h"
#include "pmm.h"
#include "print.h"
#include "string.h"
#include "timer.h"
#include "tsc.h"

/* ---- Controller registers (BAR 0) ------------------------------------------ */
#define GCAP       0x00     /* 16: stream counts; bit 0: 64-bit addresses */
#define VMIN       0x02
#define VMAJ       0x03
#define GCTL       0x08     /* bit 0: out of reset                           */
#define STATESTS   0x0E     /* 16: which codecs answered after the reset     */
#define INTCTL     0x20
#define CORBLBASE  0x40     /* the command ring ("CORB")                     */
#define CORBUBASE  0x44
#define CORBWP     0x48     /* 16: our write pointer                         */
#define CORBRP     0x4A     /* 16: its read pointer; bit 15 resets it        */
#define CORBCTL    0x4C     /* 8: bit 1 runs it                              */
#define CORBSIZE   0x4E     /* 8: bits 1:0 = 2 for 256 entries               */
#define RIRBLBASE  0x50     /* the response ring ("RIRB")                    */
#define RIRBUBASE  0x54
#define RIRBWP     0x58     /* 16: its write pointer; bit 15 resets it       */
#define RINTCNT    0x5A
#define RIRBCTL    0x5C     /* 8: bit 1 runs it                              */
#define RIRBSTS    0x5D     /* 8: bit 0 "responses came" (write 1 to clear)  */
#define RIRBSIZE   0x5E

/* A stream descriptor: 0x80 + 0x20 per stream, input streams first. */
#define SD_CTL     0x00     /* 24 bits: 0 reset, 1 run; 23:20 stream number */
#define SD_STS     0x03
#define SD_LPIB    0x04     /* the byte in the ring it reads next            */
#define SD_CBL     0x08     /* the ring's length                             */
#define SD_LVI     0x0C     /* 16: the last entry of the buffer list         */
#define SD_FMT     0x12     /* 16: rate, bits and channels                   */
#define SD_BDPL    0x18     /* the buffer descriptor list                    */
#define SD_BDPU    0x1C

#define CTL_RESET  0x01
#define CTL_RUN    0x02
#define STREAM_TAG 1        /* our stream's number on the link (1-15)        */

/* ---- Codec commands ("verbs") ---------------------------------------------- *
   A verb is codec << 28 | node << 20 | command. Most commands are 12 bits
   with an 8-bit argument; two (format, amplifier) are 4 bits with 16. */
#define GET_PARAMETER      0xF00
#define GET_CONNECTIONS    0xF02
#define GET_CONFIG_DEFAULT 0xF1C
#define SET_CONNECTION     0x701
#define SET_POWER          0x705
#define SET_STREAM         0x706
#define SET_PIN_CONTROL    0x707
#define SET_EAPD           0x70C
#define SET_FORMAT         0x2      /* 4-bit verb */
#define SET_AMP            0x3      /* 4-bit verb */

#define P_VENDOR           0x00
#define P_NODE_COUNT       0x04     /* first node 23:16, count 7:0          */
#define P_GROUP_TYPE       0x05     /* 1: an audio function group           */
#define P_WIDGET_CAPS      0x09     /* type 23:20; bit 8: connection list   */
#define P_PIN_CAPS         0x0C     /* bit 4: can output; bit 16: EAPD      */
#define P_CONNECTION_COUNT 0x0E     /* 6:0 entries; bit 7: long entries     */
#define P_OUT_AMP_CAPS     0x12     /* 14:8 steps, 6:0 the 0 dB step        */

#define TYPE_OUTPUT   0x0           /* a DAC                                 */
#define TYPE_MIXER    0x2
#define TYPE_SELECTOR 0x3
#define TYPE_PIN      0x4

#define PIN_OUT_ENABLE 0x40
#define PIN_HP_ENABLE  0x80
#define AMP_OUTPUT     (1u << 15)
#define AMP_INPUT      (1u << 14)
#define AMP_LEFT       (1u << 13)
#define AMP_RIGHT      (1u << 12)

#define CORB_ENTRIES 256
#define RIRB_ENTRIES 256
#define RING_PAGES   16             /* 64 KiB: 0.37 s at 44.1 kHz stereo */
#define BDL_ENTRIES  4              /* the ring in 4 pieces               */
#define TIMEOUT_MS   200
#define MOST_TIMEOUTS 4             /* in a row: then the codec is not asked again */
#define SEARCH_COMMANDS 20000       /* the most questions about how a codec is wired */
#define NODES        128            /* a node's number has 7 bits */

struct __attribute__((packed)) bdl_entry {
    uint64_t address;
    uint32_t length;
    uint32_t flags;                 /* bit 0: interrupt when done (unused) */
};

static volatile uint8_t *regs;
static struct pci_device pci;
static uint32_t *corb;              /* 256 commands      */
static volatile uint64_t *rirb;     /* 256 responses: low 32 bits the answer */
static uint16_t corb_wp, rirb_rp;
static uint64_t corb_phys;
static volatile uint8_t *stream;    /* our output stream's descriptor */
static uint8_t *ring;
static uint64_t ring_phys, bdl_phys;
static int codec = -1;
static uint32_t vendor;
static int dac = -1, pin = -1, mixer = -1;   /* the path: dac -> (mixer) -> pin */
static uint16_t format;
static uint64_t commands, timeouts;
static int timeouts_in_a_row;
static uint64_t last_command = UINT64_MAX;  /* while searching: `commands` may not get past this */

static uint8_t  r8(uint32_t o)  { return regs[o]; }
static uint16_t r16(uint32_t o) { return *(volatile uint16_t *)(regs + o); }
static uint32_t r32(uint32_t o) { return *(volatile uint32_t *)(regs + o); }
static void w8(uint32_t o, uint8_t v)   { regs[o] = v; }
static void w16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(regs + o) = v; }
static void w32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(regs + o) = v; }

/* Wait until (read() & mask) == want, up to TIMEOUT_MS. */
static bool wait_bits(volatile uint8_t *base, uint32_t offset, int size, uint32_t mask, uint32_t want) {
    uint64_t until = tsc_now() + tsc_per_ms * TIMEOUT_MS;
    for (;;) {
        uint32_t v = size == 1 ? base[offset] : size == 2 ? *(volatile uint16_t *)(base + offset)
                                                          : *(volatile uint32_t *)(base + offset);
        if ((v & mask) == want) return true;
        if (tsc_now() > until) return false;
        __asm__ volatile ("pause");
    }
}

/* Send one verb through the CORB and wait for its answer in the RIRB.
   Only one thread at a time: hda_init, then the sound thread. */
static bool command(int node, uint32_t verb, uint32_t *answer) {
    /* A codec that never answers, or that describes itself without end, would
       hold up the boot for hours. */
    if (timeouts_in_a_row >= MOST_TIMEOUTS || commands >= last_command) return false;
    uint32_t word = (uint32_t)codec << 28 | (uint32_t)node << 20 | verb;
    corb_wp = (corb_wp + 1) % CORB_ENTRIES;
    corb[corb_wp] = word;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    w16(CORBWP, corb_wp);
    commands++;
    uint64_t until = tsc_now() + tsc_per_ms * TIMEOUT_MS;
    while ((r16(RIRBWP) & 0xFF) == rirb_rp) {
        if (tsc_now() > until) {
            timeouts++;
            timeouts_in_a_row++;
            return false;
        }
        __asm__ volatile ("pause");
    }
    timeouts_in_a_row = 0;
    rirb_rp = (rirb_rp + 1) % RIRB_ENTRIES;
    if (answer) *answer = (uint32_t)rirb[rirb_rp];
    /* Clear the "responses came" flag. A controller counts responses up
       to RINTCNT and may wait there until this is cleared (QEMU's does). */
    w8(RIRBSTS, 0x05);
    return true;
}

static uint32_t verb12(int node, uint32_t verb, uint8_t argument) {
    uint32_t answer = 0;
    command(node, verb << 8 | argument, &answer);
    return answer;
}

static uint32_t verb4(int node, uint32_t verb, uint16_t argument) {
    uint32_t answer = 0;
    command(node, verb << 16 | argument, &answer);
    return answer;
}

static uint32_t parameter(int node, uint8_t which) {
    return verb12(node, GET_PARAMETER, which);
}

static int widget_type(int node) {
    return (int)((parameter(node, P_WIDGET_CAPS) >> 20) & 0xF);
}

/* Entry `index` of a node's connection list (the nodes feeding it). -1 if
   that is no node: the number goes into commands, next to the codec's own. */
static int connection(int node, int index) {
    uint32_t count = parameter(node, P_CONNECTION_COUNT);
    bool long_form = count & 0x80;
    int per_word = long_form ? 2 : 4;
    uint32_t word = verb12(node, GET_CONNECTIONS, (uint8_t)(index / per_word * per_word));
    int shift = (index % per_word) * (long_form ? 16 : 8);
    uint32_t other = (word >> shift) & (long_form ? 0x7FFF : 0x7F);
    return other < NODES ? (int)other : -1;
}

static int connection_count(int node) {
    if (!(parameter(node, P_WIDGET_CAPS) & (1u << 8))) return 0;
    return (int)(parameter(node, P_CONNECTION_COUNT) & 0x7F);
}

/* Unmute an amplifier at 0 dB (or its loudest step if it has no 0 dB). */
static void unmute(int node, uint32_t which) {
    uint32_t caps = parameter(node, P_OUT_AMP_CAPS);
    uint16_t gain = (uint16_t)(caps & 0x7F);
    if (gain == 0) gain = (uint16_t)((caps >> 8) & 0x7F);
    verb4(node, SET_AMP, (uint16_t)(which | AMP_LEFT | AMP_RIGHT | gain));
}

/* From an output pin, look for a DAC: directly, or through one mixer or
   selector. Sets dac and mixer; true if found. */
static bool find_dac_from(int from) {
    int n = connection_count(from);
    for (int i = 0; i < n; i++) {
        int c = connection(from, i);
        if (c < 0) continue;
        int type = widget_type(c);
        if (type == TYPE_OUTPUT) {
            verb12(from, SET_CONNECTION, (uint8_t)i);
            dac = c;
            return true;
        }
        if ((type == TYPE_MIXER || type == TYPE_SELECTOR) && mixer < 0) {
            int m = connection_count(c);
            for (int j = 0; j < m; j++) {
                int d = connection(c, j);
                if (d < 0 || widget_type(d) != TYPE_OUTPUT) continue;
                verb12(from, SET_CONNECTION, (uint8_t)i);
                if (type == TYPE_SELECTOR) verb12(c, SET_CONNECTION, (uint8_t)j);
                else verb4(c, SET_AMP, (uint16_t)(AMP_INPUT | AMP_LEFT | AMP_RIGHT | (uint16_t)j << 8));
                mixer = c;
                dac = d;
                return true;
            }
        }
    }
    return false;
}

/* Walk the codec's audio function group for an output pin with a path
   to a DAC. Pins wired to nothing (port connectivity 1) are skipped. */
static bool find_path(void) {
    uint32_t top = parameter(0, P_NODE_COUNT);
    int first_group = (int)((top >> 16) & 0xFF), groups = (int)(top & 0xFF);
    for (int g = first_group; g < first_group + groups && g < NODES; g++) {
        if ((parameter(g, P_GROUP_TYPE) & 0xFF) != 1) continue;     /* not audio */
        verb12(g, SET_POWER, 0);                                     /* D0: on */
        uint32_t nodes = parameter(g, P_NODE_COUNT);
        int first = (int)((nodes >> 16) & 0xFF), count = (int)(nodes & 0xFF);
        for (int n = first; n < first + count && n < NODES; n++) {
            if (widget_type(n) != TYPE_PIN) continue;
            if (!(parameter(n, P_PIN_CAPS) & (1u << 4))) continue;  /* cannot output */
            uint32_t config = verb12(n, GET_CONFIG_DEFAULT, 0);
            if ((config >> 30) == 1) continue;                       /* not connected */
            mixer = -1;
            if (!find_dac_from(n)) continue;
            pin = n;
            return true;
        }
    }
    return false;
}

/* Turn the path on: power, pin output, amplifiers, EAPD (an external
   amplifier some laptops need switched on). */
static void open_path(void) {
    verb12(dac, SET_POWER, 0);
    verb12(pin, SET_POWER, 0);
    if (mixer >= 0) verb12(mixer, SET_POWER, 0);
    verb12(pin, SET_PIN_CONTROL, PIN_OUT_ENABLE | PIN_HP_ENABLE);
    if (parameter(pin, P_PIN_CAPS) & (1u << 16)) verb12(pin, SET_EAPD, 0x02);
    unmute(dac, AMP_OUTPUT);
    unmute(pin, AMP_OUTPUT);
    if (mixer >= 0) unmute(mixer, AMP_OUTPUT);
}

/* The stream format: rate = base (48 or 44.1 kHz) x multiplier / divisor,
   16 bits, 2 channels. 0 if the rate cannot be made that way. */
static uint16_t make_format(uint32_t rate) {
    static const uint32_t bases[2] = { 48000, 44100 };
    for (int b = 0; b < 2; b++) {
        for (uint32_t mult = 1; mult <= 4; mult++) {
            for (uint32_t div = 1; div <= 8; div++) {
                if (bases[b] * mult != rate * div) continue;
                return (uint16_t)((uint32_t)b << 14 | (mult - 1) << 11 | (div - 1) << 8 |
                                  1u << 4 /* 16 bits */ | 1 /* 2 channels */);
            }
        }
    }
    return 0;
}

static void stream_reset(void) {
    stream[SD_CTL] = 0;                                     /* stop */
    wait_bits(stream, SD_CTL, 1, CTL_RUN, 0);
    stream[SD_CTL] = CTL_RESET;
    wait_bits(stream, SD_CTL, 1, CTL_RESET, CTL_RESET);
    stream[SD_CTL] = 0;
    wait_bits(stream, SD_CTL, 1, CTL_RESET, 0);
}

static bool hda_start(uint32_t rate) {
    uint16_t f = make_format(rate);
    if (f == 0) return false;
    format = f;
    stream_reset();
    *(volatile uint32_t *)(stream + SD_BDPL) = (uint32_t)bdl_phys;
    *(volatile uint32_t *)(stream + SD_BDPU) = (uint32_t)(bdl_phys >> 32);
    *(volatile uint32_t *)(stream + SD_CBL) = RING_PAGES * PAGE_SIZE;
    *(volatile uint16_t *)(stream + SD_LVI) = BDL_ENTRIES - 1;
    *(volatile uint16_t *)(stream + SD_FMT) = format;
    stream[SD_CTL + 2] = STREAM_TAG << 4;                   /* bits 23:20 */
    verb4(dac, SET_FORMAT, format);
    verb12(dac, SET_STREAM, STREAM_TAG << 4);               /* channel 0 first */
    stream[SD_STS] = 0x1C;                                  /* clear old status */
    stream[SD_CTL] = CTL_RUN;
    return true;
}

static void hda_stop(void) {
    stream[SD_CTL] = 0;
    wait_bits(stream, SD_CTL, 1, CTL_RUN, 0);
}

static uint32_t hda_position(void) {
    return *(volatile uint32_t *)(stream + SD_LPIB) % (RING_PAGES * PAGE_SIZE);
}

static void hda_list_driver(void) {
    kprintf("HDA: controller %x:%x, version %u.%u, at %x:%x.%x\n", pci.vendor_id, pci.device_id,
            r8(VMAJ), r8(VMIN), pci.bus, pci.device, pci.function);
    kprintf("HDA: codec %d (vendor %x), path DAC %d -> ", codec, vendor, dac);
    if (mixer >= 0) kprintf("mixer %d -> ", mixer);
    kprintf("pin %d; %lu commands, %lu timed out\n", pin, commands, timeouts);
}

static struct sound_driver driver = {
    .name = "Intel HDA",
    .start = hda_start,
    .stop = hda_stop,
    .position = hda_position,
    .list = hda_list_driver,
};

/* Reset the controller and set up the command and response rings. */
static bool controller_init(void) {
    w32(GCTL, r32(GCTL) & ~1u);                             /* into reset ... */
    if (!wait_bits(regs, GCTL, 4, 1, 0)) return false;
    w32(GCTL, r32(GCTL) | 1u);                              /* ... and out */
    if (!wait_bits(regs, GCTL, 4, 1, 1)) return false;
    timer_sleep(2);                                         /* codecs announce themselves in 521 us */
    w32(INTCTL, 0);                                         /* we poll */

    uint64_t page = pmm_alloc_page();
    if (page == 0) return false;
    corb_phys = page;
    corb = phys_to_virt(page);
    memset(corb, 0, PAGE_SIZE);
    rirb = (volatile uint64_t *)((uint8_t *)corb + 1024);   /* 1 KiB of commands, then 2 KiB of answers */

    w8(CORBCTL, 0);
    wait_bits(regs, CORBCTL, 1, 2, 0);
    w8(RIRBCTL, 0);
    wait_bits(regs, RIRBCTL, 1, 2, 0);
    w8(CORBSIZE, 2);                                        /* 256 entries */
    w8(RIRBSIZE, 2);
    w32(CORBLBASE, (uint32_t)corb_phys);
    w32(CORBUBASE, (uint32_t)(corb_phys >> 32));
    w32(RIRBLBASE, (uint32_t)(corb_phys + 1024));
    w32(RIRBUBASE, (uint32_t)((corb_phys + 1024) >> 32));
    /* Reset the CORB's read pointer: set bit 15, see it set, clear it.
       Some controllers do not show the bit: carry on after the wait. */
    w16(CORBRP, 0x8000);
    wait_bits(regs, CORBRP, 2, 0x8000, 0x8000);
    w16(CORBRP, 0);
    wait_bits(regs, CORBRP, 2, 0x8000, 0);
    w16(CORBWP, 0);
    w16(RIRBWP, 0x8000);                                    /* reset the RIRB write pointer */
    w16(RINTCNT, 0xFF);
    corb_wp = 0;
    rirb_rp = 0;
    w8(RIRBCTL, 2);                                         /* run both */
    w8(CORBCTL, 2);
    return wait_bits(regs, CORBCTL, 1, 2, 2);
}

bool hda_init(void) {
    if (!pci_find(0x04, 0x03, &pci)) return false;          /* multimedia: HD audio */
    regs = pci_map_bar(&pci, 0, 0, 0x80 + 0x20 * 30);       /* up to the last stream there can be */
    if (regs == NULL || guard_add(&pci, "hda") == NULL) return false;
    pci_enable(&pci);
    if (!controller_init()) {
        kprintf("HDA: the controller did not come out of reset\n");
        return false;
    }
    uint16_t codecs = r16(STATESTS);
    for (int c = 0; c < 15; c++) {
        if (!(codecs & (1u << c))) continue;
        codec = c;
        timeouts_in_a_row = 0;
        last_command = commands + SEARCH_COMMANDS;
        vendor = parameter(0, P_VENDOR);
        if (find_path()) break;
        codec = -1;
    }
    last_command = UINT64_MAX;
    if (codec < 0) {
        kprintf("HDA: no codec with an output\n");
        return false;
    }
    open_path();

    /* The ring, and the list of its pieces that the stream reads. */
    uint16_t gcap = r16(GCAP);
    int inputs = (gcap >> 8) & 0xF, outputs = (gcap >> 12) & 0xF;
    if (outputs == 0) return false;
    stream = regs + 0x80 + 0x20 * inputs;                   /* the first output stream */
    ring_phys = pmm_alloc_contiguous(RING_PAGES, PAGE_SIZE);
    bdl_phys = pmm_alloc_page();
    if (ring_phys == 0 || bdl_phys == 0) return false;
    ring = phys_to_virt(ring_phys);
    memset(ring, 0, RING_PAGES * PAGE_SIZE);
    struct bdl_entry *bdl = phys_to_virt(bdl_phys);
    memset(bdl, 0, PAGE_SIZE);
    uint32_t piece = RING_PAGES * PAGE_SIZE / BDL_ENTRIES;
    for (int i = 0; i < BDL_ENTRIES; i++) {
        bdl[i].address = ring_phys + (uint64_t)i * piece;
        bdl[i].length = piece;
    }
    driver.ring = ring;
    driver.ring_size = RING_PAGES * PAGE_SIZE;
    sound_register(&driver);
    kprintf("HDA: codec %d, DAC %d to pin %d\n", codec, dac, pin);
    return true;
}
