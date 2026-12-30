# Drivers and hardware

What the "Drivers and hardware" items of the review added, how each one
fits in, and how to try it in QEMU. `make run-hw` starts QEMU with all of
the hardware below; `make test` checks all of it.

```
 generic code      gfx.c   lapic.c / tsc.c   power.c   keyboard buffer   sound.c (+ /dev/audio)   blockdev.c
                     |           |              |          |      |          |                      |
 hardware code     vmm.c     refclock.c      acpi.c    serial.c  usb_hid.c  hda.c            usb_storage.c
                   (PAT)   (HPET, PM timer)  (SCI, reset)          \                              /
                                                                    usb core: xhci.c (usb.h)
```

The rule throughout: the hardware-specific file talks to the device and
offers a small interface; the generic file (the sound ring, the block
device, the keyboard buffer, power off and reboot) does not know which
device is behind it. What the drivers of PCI devices have in common is in
[drivers.md](drivers.md). The sound and USB drivers poll (spinning briefly, then
sleeping) rather than take interrupts.

## Write-combining framebuffer (item 48)

`vmm_init_pat_cpu()` programs the PAT MSR on every CPU at boot so that
entry 1 (page bit PWT alone) means write-combining instead of
write-through; the other entries keep their power-on meaning.
`vmm_set_caching(addr, length, mode)` changes the caching of a kernel
mapping (splitting huge pages where the range only covers part of one),
and `gfx_init` uses it on the framebuffer. Writes to the screen then go
out in bursts instead of one bus write per pixel; on real hardware that
is several times faster for `gfx balls` and the desktop. QEMU's TCG does
not model caching, so there it changes nothing.

Try it: `gfx info` prints the mode and `Caching: write-combining`.

## Calibration against the HPET or the ACPI PM timer (item 49)

`refclock.c` finds a reference clock in the ACPI tables: the HPET (the
"HPET" table) or else the ACPI PM timer (3.579545 MHz, from the FADT).
At boot the TSC and the local APIC timer are measured against it with a
50 ms busy wait, instead of counting PIT interrupts for 100 ms; the PIT
is still the fallback. `refclock_read()` gives a 64-bit count even for
the PM timer's 24 or 32 bits.

Try it: `clocks` shows the reference clock and what each CPU's timer
measured. `-machine hpet=off` makes it use the PM timer.

The timer runs in TSC-deadline mode where the CPU has it (CPUID says so):
the kernel writes the TSC value of the next thing to do into an MSR,
instead of a count. `lapic_timer_init` tries it once first, and stays with
the one-shot mode if no interrupt comes. QEMU's emulated CPU has only
the one-shot mode; with KVM (`make KVM=1 selftest`) both exist.
`clocks test` checks every CPU's timer in the mode it is in: no sleep may
end early or much too late, by the reference clock, and the time-slice
ticks must come at 100 Hz.

## ACPI power button and reset (item 50)

`acpi_power_button_init()` turns on the power button event in PM1, turns
off every general-purpose event (there is no AML interpreter to handle
them), and handles the SCI interrupt (IRQ 9 on PCs, level-triggered).
A press wakes the `powerbtn` thread, which runs `power_off()`: the same
clean shutdown as the `shutdown` command, which now syncs every disk
first. `power_reboot()` syncs, then uses the FADT's reset register
(I/O, memory or PCI configuration space), then the keyboard controller,
then a triple fault. The `reboot` system call goes through the same
functions, so programs get the sync too.

Try it: `acpi` shows the events and the reset register. In the QEMU
monitor (Ctrl+Alt+2), `system_powerdown` presses the button. While the machine sleeps the button only
wakes it ([power.md](power.md), which also has the speed of the CPUs).

## Serial console input (item 51)

COM1's receive interrupt (IRQ 4) feeds the same key buffer as the PS/2
keyboard. Terminal escape sequences are turned into keys (arrows, Home,
End, Delete, Page Up/Down), Enter and Backspace work, and once a key has
come in over the serial port the line editor echoes to it too. So with
`-serial stdio`, the terminal QEMU was started from is a second console.

Try it: type in the terminal QEMU runs in. `serial` shows the counts;
`serial test` sends 16 bytes through the UART in loopback mode and checks
they come back through the interrupt.

## USB: xHCI, keyboards, mice, sticks (item 52)

`xhci.c` drives the xHCI controller (USB 3, also used for USB 1 and 2
devices on QEMU's `qemu-xhci` and most PCs since 2012). `usb_attach` gives
a device an address, reads its descriptors, picks the first configuration,
and offers each interface to the class drivers. Their interface is in
`usb.h`: control transfers, opening an endpoint, and bulk or interrupt
transfers, waited for or started and checked later.

- `usb_hid.c`: keyboards and mice in the BIOS "boot protocol". A thread
  polls them every 4 ms; keys go into the keyboard buffer (US layout,
  with key repeat), movement and buttons to the mouse pointer.
- `usb_storage.c`: USB sticks and disks (bulk-only transport, SCSI
  commands). Each becomes a block device `usb0`, `usb1`, ..., so
  partitions, the block cache, the file systems and `mount` work as for
  any disk.
- `usb_hub.c`: hubs, and every port.

**Plugging in and pulling out.** The thread `usbhub` looks after the
controller's ports and those of every hub. The controller reports a change
with an event, a hub through its interrupt endpoint. What is new must sit still
for 100 ms; then the port is reset and `usb_attach` called. At boot
The driver's `probe` does the same once, so that a stick is there when the disks are
mounted; the thread starts after that (`usb_watch`).

A device that is pulled out is marked `gone`, with everything behind it if it
is a hub. Then its transfers fail at once instead of after 5 seconds, also those
that a thread is waiting for: who waits looks at the controller's port every
20 ms, and after a failed transfer asks the hub. `usb_detach` calls each class
driver's `removed`, stops the endpoints, gives the slot back and frees the memory.
A keyboard lets go of the keys it held. What happens to a stick's disk is in
[storage.md](storage.md#disks-that-are-pulled-out).

**Hubs.** A hub is a device with a class driver, whose ports the thread then looks
after too, so hubs behind hubs need nothing more: up to five, as USB allows. The
controller finds a device by its route (the port on each hub), and a low or full
speed device behind a high speed hub through that hub's transaction translator.

QEMU has only a full speed hub, so high speed and USB 3 hubs follow the
specification but were not tried. Not there: isochronous transfers, USB 3 streams,
several transaction translators in one hub (it is used as if it had one), and
more than one xHCI controller.

Try it: `make run-hw`, then `usb` lists the controller and devices, and
the stick is mounted at `/mnt/usb0p1`. The flags are

```
-device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0
-drive id=usbstick,file=build/usb.img,format=raw,if=none -device usb-storage,bus=xhci.0,drive=usbstick
```

In the QEMU monitor (Ctrl+Alt+2), this adds a hub with a stick behind it, and
pulls both out again (first `cp build/usb.img build/usb2.img`):

```
drive_add 0 id=more,file=build/usb2.img,format=raw,if=none
device_add usb-hub,id=hub,bus=xhci.0,port=4
device_add usb-storage,id=stick,bus=xhci.0,port=4.1,drive=more
device_del hub
```

## Sound

What a program uses is in [app-api.md](app-api.md#sound). Four files are behind it:

| File | What it does |
| --- | --- |
| `hda.c` | The hardware, Intel HD Audio. It resets the controller, talks to its codecs through the CORB and RIRB rings, and looks for a path to play (a DAC to an output pin) and one to record (a microphone, or else another input, to an ADC), directly or through a mixer or selector. They may be on two codecs, as in many laptops. For each it has a 64 KiB ring that the controller plays, or fills, round and round |
| `sound.c` | Streams, whatever the card. One thread, `sound`, looks every 10 ms how far the hardware got, adds every stream that plays to the ring up to 128 ms ahead, and copies what was heard to every stream that records. It alone calls the driver |
| `mix.c` | The arithmetic: other rates, volume, several sounds into one without wrapping round. It has unit tests |
| `sys_audio.c`, `sound_wav.c` | The system calls `audio_open` and `audio_control`, and `/dev/audio` |

The card always runs at 48000 Hz, 16 bits, stereo, and stops 100 ms after the last sound. If it
does not move for two seconds, or is cut off (below), every stream ends with `EIO` instead of
waiting for ever. Between two frames of a sound at another rate, the mixer draws a straight line. That is
cheap, and good enough for speech and music on small speakers; a better filter would go in `mix.c`.

Another card needs only a `struct sound_driver` (`sound.h`): for each direction a ring, and how to start it, to stop
it, and to see where it is.

`/dev/audio` (a small device file system, `devfs.c`, mounted at `/dev`) takes a WAV file, as
`cp /sounds/tone.wav /dev/audio` in a script. A new file waits for the last one to finish.
`/dev/volume` is how loud everything plays, 0 to 100 (`echo 50 > /dev/volume` in `/bin/sh`).
An app needs the permission `sound` to write to either.

Try it: `make run-hw` (it adds `-device ich9-intel-hda -device hda-duplex`), then
`run play /sounds/tone.wav`, or `run record 5 /tmp/me.wav`. `sound` shows the paths through the codecs, the streams, and
how often one ran dry. Not tried on a real computer.

## Devices are not trusted

A device can be broken, wrongly made, or built to attack the machine it is plugged
into, and what it says is input like any other. No driver may use a number that
comes from a device (a length, an index, an address, a count) before it is checked:

- **Registers:** `pci_map_bar` maps part of a BAR, and only if the BAR has it. Where a
  table of registers is, is often the device's own word. An address where memory is
  gets refused.
- **Finished requests:** an index or id is looked up among those there are, and the
  request must be one that is under way. How many a queue says are finished is never
  more than how many were sent.
- **Lengths:** never more than the buffer that was given.
- **Sizes and names of disks:** `blockdev_set_size` and `blockdev_set_model`.
- **Waiting:** every wait for a device has an end.
- **USB descriptors:** each length is checked against what was read; an endpoint
  without a sensible packet size is not used.

`devguard.c` keeps count: `guard_strike(guard, "what it did")` for what no working
device does. The first four of a device are printed as `[device] 00:04.0 (virtio) ...`,
and the `drivers` command lists every device in use, with its strikes. What a stranger
can send *through* a device (a frame from the network, a stick's descriptors) is
refused too, but is not a strike: the card or the controller did nothing wrong.

`make faultytest` plays such devices. The NVMe, AHCI, IDE and sound drivers have
the same checks, but QEMU has no way to make those devices lie, so nothing tests them.

## Devices reach only their own memory (IOMMU)

A device reads and writes memory by itself (DMA), past the CPU's page tables: one that
is broken or hostile could change the kernel. An IOMMU is a page table for devices, and
inos uses Intel's (VT-d) if the machine has one. `make IOMMU=1 run` gives QEMU's one.

```
 drivers          dma_alloc: queues, tables        blockdev.c: a request's pages,
                  packet_let_reach: frames         from submit to complete
                         \                           /
 dma.h, iommu.c         dma_allow / dma_forbid / dma_flush        (generic)
                                      |  struct iommu_ops
 vtd.c                  root, context and page tables, invalidation, faults
                        (for AMD's: another file with the same operations)
```

- **What is closed:** everything, from `iommu_init` on, which runs before any driver.
  A device without a driver reaches nothing. `guard_add` (called by `driver.c`) makes the device's own page
  tables, and if that fails the device is not used.
- **What is open:** memory from `dma_alloc`, until `dma_free`. It belongs to `devices` in
  `pmm owners`, and programs cannot map it ([Memory](memory.md)). The pages of a disk request
  only while it is under way: `blockdev.c` does that for each driver that sets
  `blockdev.guard`. Network frames are open for good, as a pool of pages that hold nothing
  else (which is why `struct packet` is not next to its buffer). Opening them one by one
  would cost two trips through the IOMMU per frame.
- **Addresses** stay the physical ones, so a driver works the same without an IOMMU.
- **How often a page was allowed** is counted in its entry, in bits that the hardware
  ignores: two requests can use the same page.
- **Taking back** ends with `dma_flush`, which waits until the IOMMU has forgotten the
  page. Only then does `blockdev_complete` tell anyone that the memory is free.
- **Faults** come as an interrupt, and count as a strike against the device.
- **No memory for a page table** would fail a disk write, so `vtd.c` keeps 32 pages back.
- **Firmware:** memory that the DMAR table says it shares with a device stays open to that
  device. A unit that only has the screen behind it stays off.
- **Old PCI bridges** ask in their own name for all that is behind them. Those devices
  share one set of tables.

`iommu` lists what each device can reach, and `iommu test` has QEMU's `edu` card try to
get at memory it was not given, may only read, or had to give back.

What it does not do:

- **Pages, not bytes:** what else is in a page of a request, the device can reach as well.
- **Interrupts:** a device can still send any MSI; there is no interrupt remapping.
- **From device to device:** PCI Express switches can pass that on without asking the IOMMU.
- **Old virtio:** QEMU lets legacy virtio disks (the kind inos drives) past its IOMMU.
  Their tables are kept all the same, but nobody looks at them.
- **AMD's IOMMU**, and Intel units from before 2008 without queued invalidation.
- **Never run on a real machine:** only QEMU's IOMMU was tried, with 3 and 4 levels of
  tables and in caching mode. Memory shared with firmware was not: QEMU has none.

## A device that misbehaves is cut off

After 16 strikes in a minute (`devguard.c`) a device is cut off until the next boot:

1. **At once**, from wherever the last strike was noticed, even an interrupt: bus mastering
   goes off, and the IOMMU sends the device's accesses nowhere.
2. **Then** the thread `devices` calls the driver's `lost` ([drivers.md](drivers.md)). That ends
   the requests under way with an error, and has the rest of the kernel go on:

| Device | What happens |
| --- | --- |
| virtio, AHCI and NVMe disks | the disk is gone, as if pulled out (`storage_disk_lost`): open files give errors |
| IDE | goes on without DMA, a word at a time: nothing is lost |
| USB controller | everything on it is gone, as if pulled out |
| Network card, sound card | as if there were none |

If the root file system is on a disk that is cut off, inos stays up but cannot read its
files. `drivers cut 00:05.0` tries it, and `make faultytest` does so for every kind of
device while programs use it.

This is a first step towards isolated drivers, and it is about **devices**. The drivers
themselves still run in the kernel, with all its rights: a mistake in a driver's own code
can still bring down inos. Moving drivers into programs would need interrupts and device
registers handed to user space. What is here is what that would build on: each device
has its own memory, and the kernel can take the device away from its driver at any time.

## Tests

- `make IOMMU=1 selftest`: everything, with an IOMMU, and `iommu test`.
- `make faultytest` (`tests/faultytest.py`): USB devices, virtio disks and disk names
  that lie.
- `make usbtest` (`tests/usbtest.py`): plugging in and pulling out sticks (unmounted,
  with a file open, and while programs write and map files), keyboards and mice,
  and hubs behind hubs, at boot and later.
- `root/tests/selftest.sh`: the USB stick (read, write, unmount, mount),
  the framebuffer caching, the clocks, `serial test`, the power button
  being armed, the USB keyboard and mouse being found, `/dev/audio`, and
  playing both test tones.
- `tests/check_audio.py`: QEMU writes what the sound card played to
  `build/test-audio.wav`; this checks that it holds a 440 Hz and a 660 Hz tone,
  and tones of 1000 and 1540 Hz at once. The microphone is a second codec that hears silence.
- `tests/hwtest.py`: boots the normal shell with QMP and talks to it over
  the serial port: typing and arrow keys over serial, typing on the USB
  keyboard and moving the USB mouse (through QMP `input-send-event`),
  pressing the power button (`system_powerdown`, the machine must switch
  itself off), and `reboot` through the ACPI reset register.

A QEMU quirk worth knowing: its HD Audio model stops answering codec
commands until the driver clears the RIRB status bit, even with the RIRB
interrupt off; `hda.c` clears it after every response.
