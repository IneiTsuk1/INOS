#include <stddef.h>
#include "refclock.h"
#include "acpi.h"
#include "pci.h"
#include "io.h"
#include "string.h"
#include "print.h"

/* ---- HPET ----------------------------------------------------------------
   ACPI's "HPET" table gives the registers' physical address (in a
   "generic address structure" at offset 40; the address itself at 44). */
#define HPET_TABLE_ADDRESS 44
#define HPET_CAPABILITIES  0x000   /* bits 63:32: the period in femtoseconds */
#define HPET_CONFIG        0x010   /* bit 0: the counter runs              */
#define HPET_COUNTER       0x0F0
#define HPET_64BIT         (1ull << 13)
#define HPET_ENABLE        1ull
#define HPET_LEGACY        2ull    /* it raises the PIT's interrupt, and the PIT does not */
#define FEMTOSECONDS       1000000000000000ull

static volatile uint64_t *hpet;
static uint64_t hpet_hz;
static bool hpet_64bit;

static uint64_t hpet_reg(uint32_t offset) {
    return hpet[offset / 8];
}

static bool hpet_init(void) {
    const struct acpi_header *table = acpi_find_table("HPET");
    if (table == NULL || table->length < HPET_TABLE_ADDRESS + 8) return false;
    uint64_t phys;
    memcpy(&phys, (const uint8_t *)table + HPET_TABLE_ADDRESS, 8);
    if (phys == 0 || (phys & 7)) return false;
    hpet = pci_map_mmio(phys, 0x400);
    if (hpet == NULL) return false;
    uint64_t caps = hpet_reg(HPET_CAPABILITIES);
    uint64_t period = caps >> 32;                   /* femtoseconds per count */
    /* The spec allows at most 100 ns (10^8 fs) per count. */
    if (period == 0 || period > 100000000ull) {
        hpet = NULL;
        return false;
    }
    hpet_hz = FEMTOSECONDS / period;
    hpet_64bit = (caps & HPET_64BIT) != 0;
    hpet[HPET_CONFIG / 8] = (hpet_reg(HPET_CONFIG) & ~HPET_LEGACY) | HPET_ENABLE;   /* the counter runs */
    return true;
}

/* ---- ACPI PM timer ---------------------------------------------------------
   The FADT gives its I/O port (offset 76) and whether it has 32 bits
   (flag TMR_VAL_EXT, bit 8 of the flags at offset 112) or 24. */
#define FADT_PM_TMR_BLK 76
#define FADT_PM_TMR_LEN 91
#define FADT_FLAGS      112
#define TMR_VAL_EXT     (1u << 8)
#define PM_TIMER_HZ     3579545ull

static uint16_t pm_port;
static bool pm_32bit;

static bool pm_timer_init(void) {
    const struct acpi_header *fadt = acpi_find_table("FACP");
    if (fadt == NULL || fadt->length < FADT_FLAGS + 4) return false;
    const uint8_t *bytes = (const uint8_t *)fadt;
    uint32_t port, flags;
    memcpy(&port, bytes + FADT_PM_TMR_BLK, 4);
    memcpy(&flags, bytes + FADT_FLAGS, 4);
    if (port == 0 || port > 0xFFFF || bytes[FADT_PM_TMR_LEN] != 4) return false;
    pm_port = (uint16_t)port;
    pm_32bit = (flags & TMR_VAL_EXT) != 0;
    return true;
}

/* ---- The reference ------------------------------------------------------- */

static enum { NONE, HPET, PM_TIMER } reference;
static uint64_t last_raw, total;         /* for widening a narrow counter */

static uint64_t raw_read(uint64_t *mask) {
    if (reference == HPET) {
        *mask = hpet_64bit ? ~0ull : 0xFFFFFFFFull;
        return hpet_64bit ? hpet_reg(HPET_COUNTER) : (uint32_t)hpet_reg(HPET_COUNTER);
    }
    *mask = pm_32bit ? 0xFFFFFFFFull : 0xFFFFFFull;
    return inl(pm_port) & *mask;
}

/* Does it count at all? Who waits for a clock that stands still waits for ever.
   Both take less than a microsecond for a count, and a read about as long. */
static bool counts(void) {
    uint64_t mask, first = raw_read(&mask);
    for (int i = 0; i < 100000; i++) {
        if (raw_read(&mask) != first) return true;
    }
    return false;
}

void refclock_init(void) {
    bool have_hpet = hpet_init();
    bool have_pm = pm_timer_init();
    reference = have_hpet ? HPET : NONE;
    if (reference == HPET && !counts()) reference = NONE;
    if (reference == NONE && have_pm) reference = PM_TIMER;
    if (reference == PM_TIMER && !counts()) reference = NONE;
    if (reference != NONE) {
        uint64_t mask;
        last_raw = raw_read(&mask);
        total = 0;
    }
}

const char *refclock_name(void) {
    return reference == HPET ? "HPET" : reference == PM_TIMER ? "ACPI PM timer" : NULL;
}

uint64_t refclock_hz(void) {
    return reference == HPET ? hpet_hz : reference == PM_TIMER ? PM_TIMER_HZ : 0;
}

uint64_t refclock_read(void) {
    if (reference == NONE) return 0;
    uint64_t mask;
    uint64_t raw = raw_read(&mask);
    total += (raw - last_raw) & mask;
    last_raw = raw;
    return total;
}

void refclock_list(void) {
    if (hpet) {
        kprintf("HPET: %lu.%06lu MHz, %s counter\n", hpet_hz / 1000000, hpet_hz % 1000000,
                hpet_64bit ? "64-bit" : "32-bit");
    } else {
        kprintf("HPET: none\n");
    }
    if (pm_port) {
        kprintf("ACPI PM timer: 3.579545 MHz, %s, port 0x%x\n", pm_32bit ? "32-bit" : "24-bit", pm_port);
    } else {
        kprintf("ACPI PM timer: none\n");
    }
    kprintf("Measured against: %s\n", refclock_name() ? refclock_name() : "the PIT (100 Hz ticks)");
}
