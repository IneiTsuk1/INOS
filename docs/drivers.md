# Drivers

Every driver of a PCI device is a `struct driver` ([`kernel/drivers/core/driver.h`](../kernel/drivers/core/driver.h)). It
says which devices it is for and what it needs. `kernel/drivers/core/driver.c` finds the devices, starts
and stops the driver, and keeps account of what each device was given. Drivers run in the
kernel, with all its rights: this is order, not isolation.

```
 the kernel       blockdev.h (disks)   netdev.h (network)   gpu.h (graphics)   sound.h   usb.h
                        |                    |                    |               |        |
 drivers          ata virtio_blk ahci nvme   e1000e            virtio_gpu         hda      xhci   edu, modules
                        \____________________|____________________|_______________|________|_______/
 driver.c         matching, starting, stopping, what a device was given
                        |                    |                      |
                  devguard.c, dma.h       msi.c                   pci.c
                  strikes, DMA memory     interrupts              registers, switching on
```

`drivers` lists the devices in use, with their strikes, DMA memory and interrupts.
`drivers known` lists the drivers, and the devices that have none.

## Writing one

```c
static int probe(struct device *d) {                    /* 0 or -errno; may sleep */
    volatile uint8_t *regs = device_map_bar(d, 0, 0, 0x1000);
    if (regs == NULL) return -EIO;
    device_enable(d);                                   /* what `needs` says, and no more */
    /* reset it; dma_alloc(d->guard, ...); device_interrupts(d, ...) */
    return 0;                                           /* it works: tell blockdev.c, netdev.c ... */
}

static const struct driver_match matches[] = { MATCH_ID(0x1234, 0x5678), { 0 } };

const struct driver my_driver = {
    .name = "mine", .class = DRIVER_OTHER, .needs = DRIVER_REGISTERS | DRIVER_DMA | DRIVER_INTERRUPTS,
    .matches = matches, .probe = probe,
};
```

One that is built in gets a line in `kernel/drivers/core/driver_table.c`. One in a module
([modules.md](modules.md)) calls `driver_register` in its `init` and `driver_unregister` in
its `exit`; `tests/modules/edudriver.c` is a complete example.

What a device says is still not to be believed: [hardware.md](hardware.md#devices-are-not-trusted)
has the rules, and they are the driver's to keep.

## From start to end

| | What happens |
| --- | --- |
| Finding | `driver_init` takes the devices from `pci_scan`. PCI devices do not come or go later. |
| Starting | `kmain` starts one class after the other (`driver_start`), in the order of the table. A device is offered to each driver that is for it, until one takes it. |
| `probe` says 0 | The device is this driver's, and no other one gets it. |
| `probe` says `-ENODEV` | "Not for me after all." Others are asked. |
| `probe` fails | The device is switched off and what it had is taken back. Later drivers may try. |
| `lost` | The device was cut off for misbehaving, until the next boot. The driver ends what waits for it. |
| `remove` | The driver has to let go. Its interrupts are off already. |

`probe`, `lost` and `remove` are called one at a time, for all drivers together.

`remove` may be `NULL`: the driver then keeps its devices until the machine is switched off.
All the built-in ones do so for now. A driver that comes from a module must have one, or
`driver_register` refuses it.

## What a driver needs

A driver gets what it declares and nothing else:

| | Without it |
| --- | --- |
| `DRIVER_REGISTERS` | `device_map_bar` refuses, and memory BARs stay off |
| `DRIVER_PORTS` | I/O ports stay off |
| `DRIVER_DMA` | `dma_alloc` and `dma_allow` refuse. With an IOMMU the device then reaches no memory |
| `DRIVER_INTERRUPTS` | `device_interrupts` refuses |
| `DRIVER_SCREEN` | The device may read no memory any more when the driver gives it up. With it, it may: the firmware's screen needs that |

This finds mistakes, and shows what a driver can do. It does not stop a driver that means harm: that
one could call `pci.c` itself. Without an IOMMU, a device that may send interrupts can also write to
memory, because that is what a message-signalled interrupt is.

## What comes back

- **Interrupts:** when `msi_disable` returns, the handler runs on no CPU and the vectors are free. One
  that was on its way finds nobody, or calls the vector's next owner once for nothing, so a handler
  must cope with having nothing to do.
- **DMA memory:** all that `dma_alloc` gave and the driver did not free. But only if the driver has said
  `device_quiet`: the device was reset, or never knew an address. If it did not, the memory is never used
  again, since the device may still write to it. The kernel log says how much that is.
- **Registers** stay mapped. Nobody uses them.
- **The old interrupt lines** (`irq_register`) are not part of this: only `ata.c` uses one, and never
  gives it back. A second driver for the same line is refused.

## What it does not do yet

- **More than one of a kind:** `e1000e.c`, `hda.c`, `xhci.c`, `ata.c` and `edu.c` keep their state in static
  variables, and leave a second device alone. The network has one card and one address, so `netdev_add`
  refuses a second card, whatever its driver.
- **Removing** built-in drivers, and network cards in general: `netdev.h` has no way to take one out.
- **Network drivers in modules:** `kexports.c` does not list `netdev_add` and the packet functions.
- **USB devices** have class drivers of their own (`usb.h`), and the PS/2, serial and timer hardware is not
  on PCI.

## Tests

- `make unit`: `tests/unit/test_driver.c` runs `driver.c` with made-up devices: who gets which, failures,
  what comes back.
- `make selftest`: the module `edudriver` takes a second `edu` card, gets an interrupt, copies memory with
  it and gives everything back, 40 times over.
- `make faultytest`: each kind of device is cut off while programs use it.
