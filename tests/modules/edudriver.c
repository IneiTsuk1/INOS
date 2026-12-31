/* For moduletest and the self-test: a driver in a module, for the second edu card
   (QEMU: -device edu, twice; the first is the kernel's own, kernel/drivers/pci/edu.c). It only
   starts if an interrupt comes and memory can be copied to the card and back, and
   if what it does not say that it needs is refused. */
#include "module.h"
#include "dma.h"
#include "driver.h"
#include "memory.h"
#include "string.h"
#include "thread.h"
#include "inos/errno.h"

/* Registers, as in kernel/drivers/pci/edu.c. */
#define EDU_IRQ_STATUS     0x24
#define EDU_IRQ_RAISE      0x60
#define EDU_IRQ_ACK        0x64
#define EDU_DMA_FROM       0x80
#define EDU_DMA_TO         0x88
#define EDU_DMA_COUNT      0x90
#define EDU_DMA_COMMAND    0x98     /* bit 0: go (until it is done), bit 1: to memory */
#define EDU_DMA_BUFFER     0x40000
#define EDU_DMA_END        (1ull << 28)

static volatile uint8_t *regs;
static int came;

static uint32_t read(uint32_t reg) { return *(volatile uint32_t *)(regs + reg); }
static void write(uint32_t reg, uint32_t value) { *(volatile uint32_t *)(regs + reg) = value; }
static void write_wide(uint32_t reg, uint64_t value) { *(volatile uint64_t *)(regs + reg) = value; }

static void interrupt(void *context) {
    write(EDU_IRQ_ACK, read(EDU_IRQ_STATUS));
    __atomic_add_fetch((int *)context, 1, __ATOMIC_RELEASE);
}

static bool idle(void) {
    for (int i = 0; i < 200; i++) {
        if (!(read(EDU_DMA_COMMAND) & 1)) return true;
        thread_sleep(5);
    }
    return false;
}

static bool copy(uint64_t from, uint64_t to, bool to_memory) {
    write_wide(EDU_DMA_FROM, from);
    write_wide(EDU_DMA_TO, to);
    write_wide(EDU_DMA_COUNT, 64);
    write_wide(EDU_DMA_COMMAND, 1 | (to_memory ? 2 : 0));
    return idle();
}

static int probe(struct device *d) {
    void *context = &came;
    uint64_t phys;
    came = 0;
    regs = device_map_bar(d, 0, 0, PAGE_SIZE);
    if (regs == NULL) return -EIO;
    device_enable(d);
    if (device_interrupts(d, 1, interrupt, &context) != 1) return -ENOSPC;
    write(EDU_IRQ_RAISE, 1);
    for (int i = 0; i < 100 && __atomic_load_n(&came, __ATOMIC_ACQUIRE) == 0; i++) thread_sleep(5);
    if (came != 1) return -EIO;

    uint8_t *memory = dma_alloc(d->guard, 2, PAGE_SIZE, &phys);
    if (memory == NULL) return -ENOMEM;
    if (phys + 2 * PAGE_SIZE <= EDU_DMA_END) {          /* it knows no more addresses */
        memset(memory, 0x5A, 64);
        if (!copy(phys, EDU_DMA_BUFFER, false) || !copy(EDU_DMA_BUFFER, phys + PAGE_SIZE, true) ||
            memcmp(memory, memory + PAGE_SIZE, 64) != 0) return -EIO;
    }
    return 0;                                           /* `remove` leaves the memory to driver.c */
}

static void remove(struct device *d) {
    write(EDU_IRQ_RAISE, 1);                            /* nobody is there to hear it */
    write(EDU_IRQ_ACK, 1);
    if (idle()) device_quiet(d);
}

static const struct driver_match matches[] = { MATCH_ID(0x1234, 0x11e8), { 0 } };

static const struct driver driver = {
    .name = "edudriver", .class = DRIVER_OTHER, .needs = DRIVER_REGISTERS | DRIVER_DMA | DRIVER_INTERRUPTS,
    .matches = matches, .probe = probe, .remove = remove,
};

/* Needs registers only, so the rest has to be refused. It never keeps the card. */
static int refused;

static int modest_probe(struct device *d) {
    uint64_t phys;
    void *context = &came;
    device_enable(d);
    refused = device_map_bar(d, 0, 0, PAGE_SIZE) != NULL && dma_alloc(d->guard, 1, PAGE_SIZE, &phys) == NULL &&
              device_interrupts(d, 1, interrupt, &context) == 0;
    device_quiet(d);
    return -ENODEV;
}

static const struct driver modest = {
    .name = "modest", .class = DRIVER_OTHER, .needs = DRIVER_REGISTERS,
    .matches = matches, .probe = modest_probe, .remove = remove,
};

static int init(void) {
    int error = driver_register(&modest);
    if (error) return error;
    driver_unregister(&modest);
    if (!refused) return -EPERM;
    error = driver_register(&driver);
    if (error) return error;
    if (driver_register(&driver) != -EEXIST) error = -EINVAL;
    if (regs == NULL || came == 0) error = -ENODEV;     /* there is no second card, or it does not work */
    if (error) driver_unregister(&driver);
    return error;
}

static void exit(void) {
    driver_unregister(&driver);
}

MODULE("edudriver", "A driver for the second edu card", init, exit);
