#include <stddef.h>
#include "devguard.h"
#include "iommu.h"
#include "lock.h"
#include "print.h"

#define MAX_GUARDS  32
#define SAID        4           /* so many strikes of a device are printed */

struct device_guard {
    struct pci_device pci;
    const char *driver;
    struct dma_space *space;
    uint32_t strikes;
    const char *last;           /* the last one */
};

static struct device_guard guards[MAX_GUARDS];
static int guard_count;         /* they are only ever added */
static struct lock guards_lock; /* for adding */

static bool same_device(const struct pci_device *a, const struct pci_device *b) {
    return a->bus == b->bus && a->device == b->device && a->function == b->function;
}

struct device_guard *guard_add(const struct pci_device *pci, const char *driver) {
    struct device_guard *g = NULL;
    struct dma_space *space;
    if (!iommu_space(pci, &space)) return NULL;
    lock_acquire(&guards_lock);
    for (int i = 0; i < guard_count && g == NULL; i++) {
        if (same_device(&guards[i].pci, pci)) g = &guards[i];
    }
    if (g == NULL && guard_count < MAX_GUARDS) {
        g = &guards[guard_count];
        g->pci = *pci;
        g->driver = driver;
        g->space = space;
        __atomic_store_n(&guard_count, guard_count + 1, __ATOMIC_RELEASE);
    }
    lock_release(&guards_lock);
    if (g == NULL) kprintf_error("devguard: no room for the %s device\n", driver);
    return g;
}

void guard_strike(struct device_guard *g, const char *what) {
    uint32_t strikes = __atomic_add_fetch(&g->strikes, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g->last, what, __ATOMIC_RELAXED);
    if (strikes > SAID) return;
    kprintf_error("[device] %02x:%02x.%u (%s) %s%s\n", g->pci.bus, g->pci.device, g->pci.function, g->driver,
                  what, strikes == SAID ? "; what else it does is only counted" : "");
}

uint32_t guard_strikes(const struct device_guard *g) {
    return __atomic_load_n(&g->strikes, __ATOMIC_RELAXED);
}

const char *guard_driver(const struct device_guard *g) {
    return g->driver;
}

struct dma_space *guard_space(const struct device_guard *g) {
    return g->space;
}

struct device_guard *guard_of_space(const struct dma_space *s) {
    for (int i = 0; i < __atomic_load_n(&guard_count, __ATOMIC_ACQUIRE); i++) {
        if (guards[i].space == s) return &guards[i];
    }
    return NULL;
}

void guard_list(void) {
    int count = __atomic_load_n(&guard_count, __ATOMIC_ACQUIRE);
    for (int i = 0; i < count; i++) {
        const struct device_guard *g = &guards[i];
        uint32_t strikes = __atomic_load_n(&g->strikes, __ATOMIC_RELAXED);
        kprintf("%02x:%02x.%u  %04x:%04x  %s: %u strike%s", g->pci.bus, g->pci.device, g->pci.function,
                g->pci.vendor_id, g->pci.device_id, g->driver, strikes, strikes == 1 ? "" : "s");
        if (strikes) kprintf(", the last one: %s", __atomic_load_n(&g->last, __ATOMIC_RELAXED));
        kprintf("\n");
    }
}
