#include <stddef.h>
#include "driver.h"
#include "dma.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "inos/errno.h"

#define MAX_DEVICES 64                  /* as pci.c */
#define MAX_DRIVERS 32

static struct device devices[MAX_DEVICES];
static int device_count;
static const struct driver *drivers[MAX_DRIVERS];
static int driver_count;
static struct mutex drivers_lock;       /* all of the above, and calls into drivers */
MUTEX_STATS(drivers, &drivers_lock, "drivers");

/* ---- For drivers ------------------------------------------------------------ */

static bool needs(const struct device *d, uint32_t what, const char *text) {
    if (d->driver->needs & what) return true;
    kprintf_error("driver: %s wants %s, but does not say that it needs them\n", d->driver->name, text);
    return false;
}

void *device_map_bar(struct device *d, int n, uint64_t offset, uint64_t size) {
    return needs(d, DRIVER_REGISTERS, "registers") ? pci_map_bar(&d->pci, n, offset, size) : NULL;
}

void device_enable(struct device *d) {
    uint32_t what = 0, needed = d->driver->needs;
    if (needed & DRIVER_PORTS) what |= PCI_PORTS;
    if (needed & DRIVER_REGISTERS) what |= PCI_MEMORY;
    if (needed & (DRIVER_DMA | DRIVER_INTERRUPTS)) what |= PCI_BUS_MASTER;     /* an MSI is a write too */
    pci_enable(&d->pci, what);
}

int device_interrupts(struct device *d, int wanted, msi_handler handler, void *const *contexts) {
    return needs(d, DRIVER_INTERRUPTS, "interrupts") ? msi_enable(&d->pci, wanted, handler, contexts) : 0;
}

void device_interrupts_off(struct device *d) {
    msi_disable(&d->pci);
}

void device_quiet(struct device *d) {
    d->quiet = true;
}

/* ---- One device and its driver, with drivers_lock held ------------------------ */

/* The driver is done with it: nothing that it was given stays in use. */
static void take_back(struct device *d) {
    if (!(d->driver->needs & DRIVER_SCREEN)) pci_disable(&d->pci);
    device_interrupts_off(d);
    uint64_t kept = dma_release(d->guard, d->quiet);
    if (kept) {
        kprintf("driver: %s left %lu KiB with %02x:%02x.%u, which may still write there: not used again\n",
                d->driver->name, kept * 4, d->pci.bus, d->pci.device, d->pci.function);
    }
    guard_release(d->guard);
    d->guard = NULL;
    d->driver = NULL;
    d->data = NULL;
}

/* From the "devices" thread, once in the life of a device. */
static void device_lost(void *arg) {
    struct device *d = arg;
    mutex_lock(&drivers_lock);
    if (d->state == DEVICE_WORKS) {
        d->state = DEVICE_LOST;
        if (d->driver->lost) d->driver->lost(d);
    }
    mutex_unlock(&drivers_lock);
}

static bool field_fits(uint16_t wanted, uint16_t is) { return wanted == MATCH_ANY || wanted == is; }

static bool is_for(const struct driver *driver, const struct pci_device *p) {
    for (const struct driver_match *m = driver->matches; m->vendor_id != 0; m++) {
        if (field_fits(m->vendor_id, p->vendor_id) && field_fits(m->device_id, p->device_id) &&
            field_fits(m->class_code, p->class_code) && field_fits(m->subclass, p->subclass) &&
            field_fits(m->prog_if, p->prog_if)) return true;
    }
    return false;
}

static void failed(struct device *d, const struct driver *driver, int error) {
    d->state = DEVICE_FAILED;
    d->error = error;
    kprintf_error("driver: %s could not start %02x:%02x.%u (error %d)\n", driver->name, d->pci.bus,
                  d->pci.device, d->pci.function, -error);
}

static void offer(struct device *d, const struct driver *driver) {
    bool free = d->state == DEVICE_FREE || d->state == DEVICE_FAILED;
    if (!free || !is_for(driver, &d->pci)) return;
    struct device_guard *guard = guard_add(&d->pci, driver->name, driver->needs & DRIVER_DMA);
    if (guard == NULL) {                                /* its page tables, with an IOMMU, or too many devices */
        failed(d, driver, -ENOMEM);
        return;
    }
    if (guard_is_cut(guard)) {                          /* that is until the next boot */
        guard_release(guard);
        return;
    }
    d->guard = guard;
    d->driver = driver;
    d->quiet = false;
    int error = driver->probe(d);
    if (error == 0) {
        d->state = DEVICE_WORKS;
        guard_on_cut(guard, device_lost, d);
        return;
    }
    take_back(d);
    d->state = DEVICE_FREE;                             /* also if an earlier driver had failed */
    if (error == -ENODEV) return;
    failed(d, driver, error);
}

static int devices_of(const struct driver *driver) {
    int count = 0;
    for (int i = 0; i < device_count; i++) count += devices[i].driver == driver;
    return count;
}

static int add_driver(const struct driver *driver) {
    if (driver_count == MAX_DRIVERS) return -ENOMEM;
    for (int i = 0; i < driver_count; i++) {
        if (strcmp(drivers[i]->name, driver->name) == 0) return -EEXIST;
    }
    drivers[driver_count++] = driver;
    for (int i = 0; i < device_count; i++) offer(&devices[i], driver);
    return 0;
}

/* ---- Registering ------------------------------------------------------------ */

void driver_init(void) {
    while (device_count < MAX_DEVICES && pci_nth(device_count, &devices[device_count].pci)) device_count++;
}

int driver_start(enum driver_class class) {
    int count = 0;
    mutex_lock(&drivers_lock);
    for (const struct driver *const *at = driver_table; *at; at++) {
        if ((*at)->class != class) continue;
        int error = add_driver(*at);
        if (error) kprintf_error("driver: %s is left out (error %d)\n", (*at)->name, -error);
        else count += devices_of(*at);
    }
    mutex_unlock(&drivers_lock);
    return count;
}

int driver_register(const struct driver *driver) {
    if (driver->name == NULL || driver->name[0] == '\0' || strlen(driver->name) >= DRIVER_NAME_MAX ||
        driver->matches == NULL || driver->probe == NULL || driver->remove == NULL) return -EINVAL;
    mutex_lock(&drivers_lock);
    int error = add_driver(driver);
    mutex_unlock(&drivers_lock);
    return error;
}

void driver_unregister(const struct driver *driver) {
    mutex_lock(&drivers_lock);
    int at = 0;
    while (at < driver_count && drivers[at] != driver) at++;
    if (at < driver_count && driver->remove) {
        for (int i = 0; i < device_count; i++) {
            struct device *d = &devices[i];
            if (d->driver != driver) continue;
            device_interrupts_off(d);
            driver->remove(d);
            take_back(d);
            d->state = DEVICE_FREE;
        }
        driver_count--;
        for (; at < driver_count; at++) drivers[at] = drivers[at + 1];
    }
    mutex_unlock(&drivers_lock);
}

/* ---- What there is ------------------------------------------------------------ */

void driver_list(void) {
    static const char *const classes[] = {
        [DRIVER_DISK] = "disk", [DRIVER_NETWORK] = "network", [DRIVER_SOUND] = "sound",
        [DRIVER_USB] = "usb", [DRIVER_DISPLAY] = "display", [DRIVER_OTHER] = "other",
    };
    mutex_lock(&drivers_lock);
    for (int i = 0; i < driver_count; i++) {
        const struct driver *driver = drivers[i];
        int count = devices_of(driver);
        kprintf("%s (%s): %d device%s, needs%s%s%s%s%s\n", driver->name, classes[driver->class], count,
                count == 1 ? "" : "s", driver->needs & DRIVER_REGISTERS ? " registers" : "",
                driver->needs & DRIVER_PORTS ? " ports" : "", driver->needs & DRIVER_DMA ? " dma" : "",
                driver->needs & DRIVER_INTERRUPTS ? " interrupts" : "", driver->remove ? ", can be removed" : "");
    }
    for (int i = 0; i < device_count; i++) {
        const struct device *d = &devices[i];
        if (d->driver) continue;
        kprintf("%02x:%02x.%u  %04x:%04x  ", d->pci.bus, d->pci.device, d->pci.function, d->pci.vendor_id,
                d->pci.device_id);
        if (d->state == DEVICE_FAILED) kprintf("did not start (error %d)\n", -d->error);
        else kprintf("no driver\n");
    }
    mutex_unlock(&drivers_lock);
}
