# Secure Boot

With UEFI Secure Boot, a PC only starts what is signed with a key that its firmware
knows. `make secure.iso` builds an image where each step checks the next one before it
runs:

| Step | Is checked by | How |
| --- | --- | --- |
| Limine (`BOOTX64.EFI`) | the firmware | our signature, with a key that the owner put in the firmware |
| `limine.conf` | Limine | its BLAKE2b hash, which is inside the signed `BOOTX64.EFI` |
| the kernel | Limine | its BLAKE2b hash, in `limine.conf` |
| kernel modules | the kernel | our signature, with a key that is inside the kernel ([modules.md](modules.md)) |

Limine is stricter when Secure Boot is on and it has a config hash inside: a file
without a hash, or with a wrong one, stops the boot, and the menu's editor is off. So the
kernel's command line cannot be changed either.

`myos.iso` stays as it is, not signed, for `make run` and for PCs with Secure Boot
off. `secure.iso` has no BIOS boot code, because a BIOS checks nothing. Both can go on
a USB stick (`dd if=secure.iso of=/dev/sdX`).

## Keys

`make secure.iso` makes them the first time, in `keys/`:

| Key | What it is for |
| --- | --- |
| `db` | Signs Limine. The one that is used for each build |
| `KEK` | May change `db` and the list of revoked signatures in the firmware |
| `PK` | The owner's: may change `KEK` |
| `module.key` | Signs kernel modules. The firmware does not know it |

The `.key` files are private. They are not in git (`.gitignore`), and nobody else
should have them: who has `db.key` can sign anything for your PC. Keep a copy somewhere
safe, `PK.key` and `KEK.key` above all, which no build needs. `make KEYS=DIR` takes them
from another place.

## On a real PC

You need `sbsigntool` (`sudo apt install sbsigntool`) for `make secure.iso`. Then:

1. Copy `keys/db.cer`, `KEK.cer` and `PK.cer` to a FAT USB stick. These are the public halves.
2. In the firmware's setup, find the Secure Boot page and add (**append**) `db.cer` to
   `db`. On most PCs that is all. Keep the keys that are there: the firmware of
   graphics cards and other parts is often signed with Microsoft's, and without those the
   PC may show no picture. Windows needs them too.
3. Some PCs only let you put in all the keys yourself ("setup mode", "custom
   keys"). Then add `db`, `KEK` and, last, `PK`, which ends setup mode.
4. Switch Secure Boot on, and boot `secure.iso`.

The menus differ from maker to maker. This was tested in QEMU, not yet on a real PC.

## Testing it

```bash
sudo apt install ovmf sbsigntool python3-virt-firmware
make secureboottest
```

boots QEMU with the real UEFI firmware (OVMF) and our keys in it, six times. `secure.iso` has to
boot up to the signed module. Each of these has to be refused, by the link that is
responsible: an image that is not signed, one with a stranger's signature, and
ones where Limine, `limine.conf` or the kernel was changed.

## What it does not protect

- **The disk.** The programs in `/bin`, init among them, and `/etc` are not checked. Who can
  change the disk in another PC can change those. The kernel stays what it was,
  and they cannot load a module, but they can be root. This needs a read-only,
  hashed system partition (as dm-verity) or an encrypted disk.
- **Recovery mode** is in the menu, and gives root's shell without a password to
  whoever sits at the keyboard. Take that entry out of `limine.conf` before
  building `secure.iso` for a PC that others can reach.
- **Going back.** An older `secure.iso` that you signed still boots, with the bugs that
  it had. Its hash can be put in the firmware's `dbx`, by hand.
- **The firmware itself**, and its setup screen: give that a password, or
  anyone can switch Secure Boot off.

The kernel does not say whether Secure Boot was on. It could not know: who can
replace the kernel can replace that message too. Look in the firmware's setup.
