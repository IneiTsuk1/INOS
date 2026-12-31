#include <stddef.h>
#include "devguard.h"
#include "driver.h"
#include "heap.h"
#include "iommu.h"
#include "lock.h"
#include "memory.h"
#include "msi.h"
#include "print.h"
#include "thread.h"
#include "tsc.h"

#define MAX_GUARDS  32
#define SAID        4           /* so many strikes of a device are printed */
#define MOST_STRIKES 16         /* and after so many within WINDOW_US it is cut off: one */
#define WINDOW_US   60000000    /*   that goes wrong once a day can still be of use */

/* Memory from dma_alloc. */
struct piece {
    struct piece *next;
    uint64_t phys, pages;
};

struct device_guard {
    struct pci_device pci;
    char driver[DRIVER_NAME_MAX];       /* a copy: the driver may be a module, and go */
    bool used;                          /* a driver has the device now */
    bool dma;
    struct lock lock;                   /* guards the two below */
    struct piece *pieces;
    uint64_t dma_pages;                 /* in them */
    struct dma_space *space;
    uint32_t strikes;
    const char *last;           /* the last one */
    uint64_t since;             /* TSC: when the window began, */
    uint32_t recent;            /*   and the strikes in it */
    bool cut;
    void (*lost)(void *context);
    void *context;
    bool told;                  /* `lost` was called */
};

static struct device_guard guards[MAX_GUARDS];
static int guard_count;         /* they are only ever added */
static struct lock guards_lock; /* for adding, and who has it */
static struct thread *keeper;   /* calls `lost` */

static bool same_device(const struct pci_device *a, const struct pci_device *b) {
    return a->bus == b->bus && a->device == b->device && a->function == b->function;
}

/* Whoever reads the name meanwhile finds an end to it, always: the last byte stays 0. */
static void set_driver(struct device_guard *g, const char *driver) {
    size_t i = 0;
    for (; driver[i] && i < sizeof(g->driver) - 1; i++) g->driver[i] = driver[i];
    for (; i < sizeof(g->driver); i++) g->driver[i] = '\0';
}

struct device_guard *guard_add(const struct pci_device *pci, const char *driver, bool dma) {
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
        g->space = space;
        set_driver(g, driver);
        __atomic_store_n(&guard_count, guard_count + 1, __ATOMIC_RELEASE);
    }
    if (g) {
        set_driver(g, driver);
        g->dma = dma;
        __atomic_store_n(&g->used, true, __ATOMIC_RELEASE);
    }
    lock_release(&guards_lock);
    if (g == NULL) kprintf_error("devguard: no room for the %s device\n", driver);
    return g;
}

void guard_release(struct device_guard *g) {
    __atomic_store_n(&g->used, false, __ATOMIC_RELEASE);
}

static bool is_used(const struct device_guard *g) {
    return __atomic_load_n(&g->used, __ATOMIC_ACQUIRE);
}

/* ---- What memory it has ------------------------------------------------------ */

bool guard_dma(const struct device_guard *g) {
    return g->dma;
}

bool guard_note(struct device_guard *g, uint64_t phys, uint64_t pages) {
    struct piece *p = kmalloc(sizeof(*p));
    if (p == NULL) return false;
    p->phys = phys;
    p->pages = pages;
    lock_acquire(&g->lock);
    p->next = g->pieces;
    g->pieces = p;
    g->dma_pages += pages;
    lock_release(&g->lock);
    return true;
}

bool guard_forget(struct device_guard *g, uint64_t phys, uint64_t pages) {
    lock_acquire(&g->lock);
    struct piece **link = &g->pieces;
    while (*link && ((*link)->phys != phys || (*link)->pages != pages)) link = &(*link)->next;
    struct piece *p = *link;
    if (p) {
        *link = p->next;
        g->dma_pages -= pages;
    }
    lock_release(&g->lock);
    kfree(p);
    return p != NULL;
}

bool guard_any_noted(struct device_guard *g, uint64_t *phys, uint64_t *pages) {
    lock_acquire(&g->lock);
    const struct piece *p = g->pieces;
    if (p) {
        *phys = p->phys;
        *pages = p->pages;
    }
    lock_release(&g->lock);
    return p != NULL;
}

void guard_strike(struct device_guard *g, const char *what) {
    uint32_t strikes = __atomic_add_fetch(&g->strikes, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g->last, what, __ATOMIC_RELAXED);
    if (strikes <= SAID) {
        kprintf_error("[device] %02x:%02x.%u (%s) %s%s\n", g->pci.bus, g->pci.device, g->pci.function, g->driver,
                      what, strikes == SAID ? "; what else it does is only counted" : "");
    }
    uint64_t now = tsc_now();
    if (tsc_to_us(now - __atomic_load_n(&g->since, __ATOMIC_RELAXED)) > WINDOW_US) {
        __atomic_store_n(&g->since, now, __ATOMIC_RELAXED);
        __atomic_store_n(&g->recent, 0, __ATOMIC_RELAXED);
    }
    if (__atomic_add_fetch(&g->recent, 1, __ATOMIC_RELAXED) >= MOST_STRIKES) guard_cut(g, "it did too much wrong");
}

/* ---- Cutting off ------------------------------------------------------------ */

void guard_cut(struct device_guard *g, const char *why) {
    if (__atomic_exchange_n(&g->cut, true, __ATOMIC_ACQ_REL)) return;
    pci_disable(&g->pci);
    iommu_cut(g->space);
    kprintf_error("[device] %02x:%02x.%u (%s) is cut off: %s\n", g->pci.bus, g->pci.device, g->pci.function,
                  g->driver, why);
    /* Those that the IOMMU cannot tell from it have lost their memory too. */
    for (int i = 0; g->space && i < __atomic_load_n(&guard_count, __ATOMIC_ACQUIRE); i++) {
        if (guards[i].space == g->space) guard_cut(&guards[i], "it is behind the same bridge as one that was");
    }
    struct thread *t = __atomic_load_n(&keeper, __ATOMIC_ACQUIRE);
    if (t) thread_unblock(t);
}

void guard_on_cut(struct device_guard *g, void (*lost)(void *context), void *context) {
    g->context = context;
    __atomic_store_n(&g->lost, lost, __ATOMIC_SEQ_CST);
    struct thread *t = __atomic_load_n(&keeper, __ATOMIC_ACQUIRE);
    if (guard_is_cut(g) && t) thread_unblock(t);        /* it was cut off while it was set up */
}

bool guard_is_cut(const struct device_guard *g) {
    return __atomic_load_n(&g->cut, __ATOMIC_SEQ_CST);
}

struct device_guard *guard_at(uint8_t bus, uint8_t device, uint8_t function) {
    const struct pci_device there = { .bus = bus, .device = device, .function = function };
    for (int i = 0; i < __atomic_load_n(&guard_count, __ATOMIC_ACQUIRE); i++) {
        if (is_used(&guards[i]) && same_device(&guards[i].pci, &there)) return &guards[i];
    }
    return NULL;
}

static void keeper_main(void *arg) {
    (void)arg;
    for (;;) {
        bool any = false;
        for (int i = 0; i < __atomic_load_n(&guard_count, __ATOMIC_ACQUIRE); i++) {
            struct device_guard *g = &guards[i];
            void (*lost)(void *) = __atomic_load_n(&g->lost, __ATOMIC_SEQ_CST);
            if (!guard_is_cut(g) || g->told || lost == NULL) continue;
            g->told = any = true;
            lost(g->context);
        }
        /* thread_block returns at once if one was cut off meanwhile. But `lost`
           sleeps too, and that may have used up the wake-up: then look again. */
        if (!any) thread_block();
    }
}

void guard_init(void) {
    struct thread *t = thread_create_paused("devices", keeper_main, NULL);
    if (t == NULL) return;
    __atomic_store_n(&keeper, t, __ATOMIC_RELEASE);
    thread_resume(t);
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
        if (!is_used(g)) continue;
        uint32_t strikes = __atomic_load_n(&g->strikes, __ATOMIC_RELAXED);
        kprintf("%02x:%02x.%u  %04x:%04x  %s: %s%u strike%s", g->pci.bus, g->pci.device, g->pci.function,
                g->pci.vendor_id, g->pci.device_id, g->driver, guard_is_cut(g) ? "cut off, " : "", strikes, strikes == 1 ? "" : "s");
        if (strikes) kprintf(", the last one: %s", __atomic_load_n(&g->last, __ATOMIC_RELAXED));
        uint64_t pages = __atomic_load_n(&g->dma_pages, __ATOMIC_RELAXED);
        int vectors = msi_vectors(&g->pci);
        if (pages) kprintf("; %lu KiB for DMA", pages * (PAGE_SIZE / 1024));
        if (vectors) kprintf("; %d interrupt%s", vectors, vectors == 1 ? "" : "s");
        kprintf("\n");
    }
}
