#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "devguard.h"
#include "msi.h"
#include "pci.h"

/* What every driver of a PCI device has in common (docs/drivers.md). A driver
   says which devices it is for and what it needs of the machine; driver.c finds
   them, starts and stops the driver, and keeps account of what each device has
   been given, so that all of it comes back.

   What a device then does for the rest of the kernel is not here. For that each
   kind has an interface of its own, which `probe` registers with: blockdev.h
   for disks, netdev.h for network cards, gpu.h for graphics cards, sound.h, usb.h. */

struct device;

/* The kinds, in no order. kmain starts them one after the other. */
enum driver_class { DRIVER_DISK, DRIVER_NETWORK, DRIVER_SOUND, DRIVER_USB, DRIVER_DISPLAY, DRIVER_OTHER };

/* What a driver needs. It gets nothing else: the device is not switched on for
   it, and the functions below refuse. Interrupts are messages that the device
   writes to memory, so without an IOMMU a device with DRIVER_INTERRUPTS and
   without DRIVER_DMA is only trusted to write nothing else. */
#define DRIVER_REGISTERS  (1u << 0)     /* memory BARs: device_map_bar */
#define DRIVER_PORTS      (1u << 1)     /* I/O ports */
#define DRIVER_DMA        (1u << 2)     /* the device reads and writes memory (dma.h) */
#define DRIVER_INTERRUPTS (1u << 3)     /* device_interrupts */
#define DRIVER_SCREEN     (1u << 4)     /* the firmware's screen comes from the device's own reading of
                                           memory: it goes on reading when the driver gives it up */

/* Which devices a driver is for. A list of these ends with one of all zeros. */
#define MATCH_ANY 0xFFFF
struct driver_match {
    uint16_t vendor_id, device_id;              /* or MATCH_ANY */
    uint16_t class_code, subclass, prog_if;     /* or MATCH_ANY */
};
#define MATCH_ID(vendor, device)          { vendor, device, MATCH_ANY, MATCH_ANY, MATCH_ANY }
#define MATCH_CLASS(class, subclass, interface) { MATCH_ANY, MATCH_ANY, class, subclass, interface }

struct driver {
    const char *name;                   /* as `drivers` shows it: under DRIVER_NAME_MAX characters */
    enum driver_class class;
    uint32_t needs;                     /* DRIVER_... */
    const struct driver_match *matches;

    /* Make the device work: 0 or -errno. -ENODEV means "it is not for me after
       all": then other drivers are asked. After a failure driver.c takes back what
       the device was given (see device_quiet). */
    int (*probe)(struct device *d);

    /* The driver has to let go of the device, which works or was cut off. Its
       interrupts are off already. When this returns, nobody uses the device or
       `data` any more. NULL: it cannot, and keeps its devices until the machine
       is switched off. */
    void (*remove)(struct device *d);

    /* The device was cut off (devguard.h): end what waits for it, and have the
       rest of the kernel go on without it. May be NULL. `remove` can still come. */
    void (*lost)(struct device *d);
};

/* probe, remove and lost may sleep. They are called one at a time, for all
   drivers together, and must not register drivers themselves. */

#define DRIVER_NAME_MAX 24

enum device_state {
    DEVICE_FREE,                        /* no driver has it */
    DEVICE_WORKS,
    DEVICE_FAILED,                      /* `probe` failed with `error` */
    DEVICE_LOST,                        /* it was cut off */
};

struct device {
    struct pci_device pci;
    struct device_guard *guard;         /* for dma.h and guard_strike */
    void *data;                         /* the driver's own */

    /* The rest is for driver.c. */
    const struct driver *driver;
    enum device_state state;
    int error;
    bool quiet;
};

/* ---- For drivers, from probe on ------------------------------------------- */

/* As pci_map_bar. Before device_enable if possible: asking for a BAR's size
   switches it off for a moment. NULL also without DRIVER_REGISTERS. */
void *device_map_bar(struct device *d, int n, uint64_t offset, uint64_t size);

/* Switch on what the driver needs, and off what it does not. */
void device_enable(struct device *d);

/* As msi_enable: 0 if there are none to be had, or without DRIVER_INTERRUPTS. */
int device_interrupts(struct device *d, int wanted, msi_handler handler, void *const *contexts);

/* No more of them, and the handler is not running on any CPU either. Not from
   the handler. driver.c does it before `remove` and after a failed `probe`. */
void device_interrupts_off(struct device *d);

/* The driver promises that the device uses no memory any more: it was reset, or
   never told where any is. In `remove`, or before `probe` fails. Memory from
   dma_alloc goes back only after this. Without it, it stays taken for good,
   because the device may still write to it. */
void device_quiet(struct device *d);

/* ---- Registering ------------------------------------------------------------ */

/* Find the devices, once, after pci_scan. */
void driver_init(void);

/* Start the kernel's own drivers of this class (driver_table.c), in the order of
   the table. Returns how many devices they have. */
int driver_start(enum driver_class class);

/* One that comes later, from a module: it is offered every device that no driver
   has. 0 (also if there is none for it), -EINVAL: it is not complete, above
   all it has no `remove`. -EEXIST: its name is taken. -ENOMEM: too many. */
int driver_register(const struct driver *driver);

/* It lets go of its devices, and none of its code is used any more. Other drivers
   are not offered them. */
void driver_unregister(const struct driver *driver);

/* The kernel's own drivers, up to a NULL. */
extern const struct driver *const driver_table[];

/* `drivers known`: every driver, what it needs and has, and the devices without. */
void driver_list(void);
