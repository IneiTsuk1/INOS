/* Drivers and their devices (kernel/drivers/core/driver.c, with the real devguard.c and iommu.c
   below it): who gets which device, and what comes back when a driver fails or
   goes. The machine is a list of made-up PCI functions. */
#include "unit.h"
#include "kernel_stubs.h"
#include "cmdline.h"
#include "dma.h"
#include "driver.h"
#include "iommu.h"
#include "memory.h"
#include "pmm.h"
#include "string.h"
#include "thread.h"
#include "inos/errno.h"

/* ---- The machine ---- */

static const struct pci_device machine[] = {
    { .device = 1, .vendor_id = 0x1111, .device_id = 1, .class_code = 0x02 },
    { .device = 2, .vendor_id = 0x1111, .device_id = 2, .class_code = 0x01, .subclass = 0x08, .prog_if = 0x02 },
    { .device = 3, .vendor_id = 0x2222, .device_id = 1, .class_code = 0x01, .subclass = 0x08, .prog_if = 0x02 },
};
#define MACHINE (int)(sizeof(machine) / sizeof(machine[0]))

static uint32_t enabled[SIMULATED_GPU + 1];            /* PCI_..., by device number */
static int vectors[4];
static long pages_out;                  /* taken from the page allocator, not given back */

uint64_t hhdm_offset;                   /* here a physical address is the host's own */

bool pci_nth(int index, struct pci_device *out) {
    if (index >= MACHINE) return false;
    *out = machine[index];
    return true;
}
void pci_enable(const struct pci_device *d, uint32_t what) { enabled[d->device] = what; }
void pci_disable(const struct pci_device *d) { enabled[d->device] &= ~PCI_BUS_MASTER; }
void *pci_map_bar(const struct pci_device *d, int n, uint64_t offset, uint64_t size) {
    static uint8_t registers[64];
    if (d->device == SIMULATED_GPU) return simulated_bar(n, offset, size);
    return offset + size <= sizeof(registers) ? registers + offset : NULL;
}
int msi_enable(const struct pci_device *d, int wanted, msi_handler handler, void *const *contexts) {
    (void)handler; (void)contexts;
    return vectors[d->device] = wanted;
}
void msi_disable(const struct pci_device *d) { vectors[d->device] = 0; }
int msi_vectors(const struct pci_device *d) { return vectors[d->device]; }

static uint64_t take(uint64_t pages) {
    static _Alignas(4096) uint8_t memory[8192 * PAGE_SIZE];     /* used once: the run is short */
    static uint64_t used;
    if (used + pages > 8192) return 0;
    used += pages;
    pages_out += (long)pages;
    return (uint64_t)memory + (used - pages) * PAGE_SIZE;
}
uint64_t pmm_alloc_page_for(enum page_owner owner) { (void)owner; return take(1); }
uint64_t pmm_alloc_contiguous(uint64_t pages, uint64_t alignment) { (void)alignment; return take(pages); }
void pmm_set_owner(uint64_t phys, uint64_t pages, enum page_owner owner) { (void)phys; (void)pages; (void)owner; }
void pmm_free_page(uint64_t phys) { (void)phys; pages_out--; }
void pmm_free_contiguous(uint64_t phys, uint64_t pages) { (void)phys; pages_out -= (long)pages; }
void thread_unblock(struct thread *t) { (void)t; }

const struct driver *const driver_table[] = { NULL };

/* ---- A driver that does as it is told ---- */

static int result;                      /* what probe says */
static bool quiet;
static int probes, removes, on_at_remove;
static uint64_t dma;

static int probe(struct device *d) {
    void *context = NULL;
    probes++;
    device_enable(d);
    d->data = &probes;
    device_interrupts(d, 2, NULL, &context);
    dma_alloc(d->guard, 1, PAGE_SIZE, &dma);
    dma_alloc(d->guard, 3, PAGE_SIZE, &dma);
    if (result && quiet) device_quiet(d);
    return result;
}

static void remove(struct device *d) {
    removes++;
    on_at_remove += vectors[d->pci.device];
    if (quiet) device_quiet(d);
}

static const struct driver_match any_nvme[] = { MATCH_CLASS(0x01, 0x08, 0x02), { 0 } };
static const struct driver_match one_id[] = { MATCH_ID(0x3333, 1), MATCH_ID(0x1111, 1), { 0 } };

static const struct driver disks = {
    .name = "disks", .class = DRIVER_DISK, .needs = DRIVER_REGISTERS | DRIVER_DMA | DRIVER_INTERRUPTS,
    .matches = any_nvme, .probe = probe, .remove = remove,
};
static const struct driver one = {
    .name = "one", .class = DRIVER_NETWORK, .needs = DRIVER_PORTS, .matches = one_id, .probe = probe, .remove = remove,
};
static const struct driver second = {
    .name = "second", .class = DRIVER_DISK, .needs = DRIVER_DMA, .matches = any_nvme, .probe = probe, .remove = remove,
};

static void start(int probe_says, bool is_quiet) {
    static bool found;
    if (!found) driver_init();
    found = true;
    result = probe_says;
    quiet = is_quiet;
    probes = removes = on_at_remove = 0;
    pages_out = 0;
}

static bool listed(const char *text) {
    stub_forget_printed();
    driver_list();
    size_t n = strlen(text);
    for (const char *at = stub_printed; *at; at++) if (strncmp(at, text, n) == 0) return true;
    return false;
}

TEST(driver_comes_and_goes) {
    start(0, true);
    CHECK_INT(driver_register(&disks), 0);
    CHECK_INT(probes, 2);                               /* both of that class, and not the third */
    CHECK_INT(enabled[2], PCI_MEMORY | PCI_BUS_MASTER);
    CHECK_INT(vectors[3], 2);
    CHECK_INT(pages_out, 8);
    CHECK_TEXT(guard_driver(guard_at(0, 2, 0)), "disks");
    CHECK(guard_at(0, 1, 0) == NULL);
    CHECK(listed("disks (disk): 2 devices, needs registers dma interrupts, can be removed"));
    CHECK(listed("00:01.0  1111:0001  no driver"));
    driver_unregister(&disks);
    CHECK_INT(removes, 2);
    CHECK_INT(on_at_remove, 0);                         /* no interrupt can come into `remove` */
    CHECK_INT(vectors[2] + vectors[3], 0);
    CHECK_INT(pages_out, 0);
    CHECK_INT(enabled[2] & PCI_BUS_MASTER, 0);
    CHECK(guard_at(0, 2, 0) == NULL);
    driver_unregister(&disks);                          /* it is gone: nothing happens */
    CHECK_INT(removes, 2);
}

TEST(driver_that_fails) {
    start(-EIO, true);
    CHECK_INT(driver_register(&disks), 0);
    CHECK_INT(pages_out, 0);                            /* all came back */
    CHECK_INT(vectors[2] + vectors[3], 0);
    CHECK_INT(enabled[2] & PCI_BUS_MASTER, 0);
    CHECK(listed("did not start (error 5)"));
    driver_unregister(&disks);
    CHECK_INT(removes, 0);                              /* it never had one */

    start(-EIO, false);                                 /* the device may still write */
    driver_register(&disks);
    CHECK_INT(pages_out, 8);
    driver_unregister(&disks);
    CHECK_INT(pages_out, 8);
    start(0, true);                                     /* that memory is not the next one's to free */
    driver_register(&disks);
    driver_unregister(&disks);
    CHECK_INT(pages_out, 0);
}

TEST(driver_order) {
    start(0, true);
    driver_register(&disks);
    CHECK_INT(driver_register(&second), 0);
    CHECK_INT(probes, 2);                               /* taken: it is not asked */
    driver_unregister(&disks);
    CHECK_INT(probes, 2);
    driver_unregister(&second);

    start(-ENODEV, true);                               /* "not for me": the next one is asked */
    driver_register(&disks);
    CHECK(!listed("did not start"));
    result = 0;
    driver_register(&second);
    CHECK_INT(probes, 4);
    CHECK_TEXT(guard_driver(guard_at(0, 3, 0)), "second");
    driver_unregister(&disks);
    driver_unregister(&second);
}

TEST(driver_needs) {
    start(0, true);
    CHECK_INT(driver_register(&one), 0);                /* the second line of its list */
    CHECK_INT(probes, 1);
    CHECK_INT(enabled[1], PCI_PORTS);
    CHECK_INT(vectors[1], 0);
    CHECK_INT(pages_out, 0);
    driver_unregister(&one);
}

TEST(driver_refused) {
    start(0, true);
    struct driver bad = disks;
    bad.remove = NULL;
    CHECK_INT(driver_register(&bad), -EINVAL);
    bad = disks;
    bad.name = "a name that is too long for the list";
    CHECK_INT(driver_register(&bad), -EINVAL);
    driver_register(&disks);
    bad.name = "disks";
    CHECK_INT(driver_register(&bad), -EEXIST);
    CHECK_INT(probes, 2);
    driver_unregister(&disks);
}

TEST(driver_after_cut) {
    start(0, true);
    driver_register(&disks);
    guard_cut(guard_at(0, 3, 0), "a test");
    CHECK_INT(enabled[3] & PCI_BUS_MASTER, 0);
    driver_unregister(&disks);
    CHECK_INT(pages_out, 0);
    driver_register(&disks);                            /* the other one still works */
    CHECK_INT(probes, 3);
    CHECK(guard_at(0, 3, 0) == NULL);
    driver_unregister(&disks);
}

TEST(dma_free_checks) {
    uint64_t phys;
    start(0, true);
    driver_register(&disks);
    struct device_guard *g = guard_at(0, 2, 0);
    CHECK(dma_alloc(g, 2, PAGE_SIZE, &phys) != NULL);
    CHECK_INT(pages_out, 6);                            /* (the third device was cut off above) */
    dma_free(g, phys, 1);                               /* not what it was given */
    CHECK_INT(pages_out, 6);
    dma_free(g, phys, 2);
    dma_free(g, phys, 2);                               /* twice */
    CHECK_INT(pages_out, 4);
    driver_unregister(&disks);
    CHECK_INT(pages_out, 0);
}
