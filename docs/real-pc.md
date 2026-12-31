# inos on a real PC

`make usb.img` makes the image of a USB stick that starts inos on a 64-bit PC, with a BIOS or with
64-bit or 32-bit UEFI firmware. `make usb.zip` is the same, small enough to send.

Tried on one real PC: an ASUS laptop with a Celeron N2840 (Bay Trail) starts from it to the desktop, with
its graphics, disk, sound and USB. All else that is said here was checked in QEMU (`make usbboottest`).

## Write the stick

All that was on the stick is lost. It needs 400 MB.

- **Windows:** [Rufus](https://rufus.ie) or [balenaEtcher](https://etcher.balena.io): choose the stick and
  `usb.zip` or `usb.img`, and start. If Rufus asks, choose the DD image mode. If Windows then offers to
  format a drive, say no: it does not know the second partition, which is inos's.
- **Linux:** `sudo dd if=usb.img of=/dev/sdX bs=4M conv=fsync`, where `/dev/sdX` is the stick (`lsblk` shows it),
  not a partition of it.

## Start the PC from it

1. Switch **Secure Boot** off in the firmware's setup screen: the stick is not signed
   ([secure-boot.md](secure-boot.md) has the CD image that is). Where there is a setting for **xHCI** or
   **USB 3.0**, it should be on, not "auto" or "disabled".
2. Plug the stick in, and choose it in the firmware's boot menu (often F12, F9 or Esc when the PC starts).
3. The menu starts the first entry after 5 seconds. Messages go by, and then the login screen comes.

| Entry | What it is for |
| --- | --- |
| INOS | From the stick. Changes are kept |
| INOS from memory | From a copy that Limine reads into memory. Changes are lost, and nothing is written to the root file system |
| INOS (recovery mode) | The messages and root's shell on the whole screen |
| INOS without the graphics driver | For a PC whose screen stays black when the login screen should come: the CPU draws on the firmware's screen (`nogpu`) |

If inos cannot read the stick, the first entry goes on with the copy in memory too, and says so. The firmware
could read the stick, or inos would not be running.

inos changes nothing on the PC's own disks ([storage.md](storage.md#whose-disk-it-is)).

## If it does not work

`inos-report.txt` on the stick's first partition, which Windows can open, has the PC's devices, what
the drivers made of them, and all messages. It is written before the first program starts, and again when the login
screen is there or did not come. In recovery mode, `report | less` shows the same. If there is no report, a photograph of the last messages says
how far it got.

## How it works

| Part | What |
| --- | --- |
| `usb/limine.conf` | The menu. `verbose` and `report` on a command line are what the first start on a new PC needs; take them out for a quiet one |
| `tools/make_usb_image.py` | Partition 1: FAT32, `INOS-DATA`, so inos has it at `/fat`: Limine, the kernel, `root.img`. Partition 2: ext2, `inos-root`, 256 MB (`USB_ROOT_SIZE`) |
| `kernel/drivers/storage/ramdisk.c` | The copy in memory as the disk `ram0`. Its memory is given back when inos starts from a disk |
| `kernel/fs/vfs/storage.c` | Waits up to 5 seconds for a disk to start from, then takes `ram0` |
| `kernel/core/report.c` | The report, and the command `report [FILE]` |

What a real PC has, or lacks, that QEMU's usual machine does not:

- **No serial port.** Nothing waits for one that does not answer.
- **USB ports that belong to an EHCI controller.** Intel's chipsets up to 2015 have both kinds, and the firmware
  may leave the ports with the older one, for which inos has no driver. `take_ports` in `xhci.c` gives them all to xHCI, as Linux does.
  QEMU has no such chipset. On the laptop above, the stick and the camera are found on xHCI.
- **Sticks that do not know SYNCHRONIZE CACHE.** They have no cache. Before, that counted as a failed write, and
  the file system could not be mounted to write.
- **A keyboard controller as UEFI leaves it**, maybe without its interrupt or the translation of key codes: `keyboard_init` sets both.
- **A touchpad instead of a mouse.** Many say they are a PS/2 mouse, but not as fast or as plainly as QEMU's:
  `mouse_init` resets it, waits by the clock, and does not take a key's byte for its answer. The report's part "Mouse" has
  every byte of that. FocalTech's are not asked for a wheel, which would stop them. "Devices that the firmware names" shows
  whose touchpad it may be, and `PNP0C50` there means one on I2C.
- **No interval timer** (it is switched off in some newer PCs), or an HPET that stands still or has taken its
  place: `timer_check`, `refclock_init`.
- **A screen that is slow to read.** Scrolling text draws what changed, and copies nothing.

Not there: drivers for Wi-Fi, for network cards other than Intel's e1000e, for touchpads and disks on I2C and eMMC, and for USB controllers
other than xHCI. A touchpad or keyboard that acts as a PS/2 one works, and so do USB ones.
