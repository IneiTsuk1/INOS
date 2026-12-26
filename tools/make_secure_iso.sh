#!/bin/sh
# Make a CD image (it can go on a USB stick too) that boots with UEFI Secure
# Boot on, and only as it was made (docs/secure-boot.md):
#   the firmware checks the signature on Limine (KEYS/db.key)
#   Limine checks limine.conf: its BLAKE2b hash is inside the signed Limine
#   limine.conf has the kernel's hash, and the kernel has the modules' key
#     tools/make_secure_iso.sh KERNEL LIMINE.CONF KEYS OUT.iso
# It has no BIOS boot code: a BIOS checks nothing.
set -eu
kernel=$1 config=$2 keys=$3 out=$4
work=$out.root
rm -rf "$work"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/boot/limine" "$work/EFI/BOOT"
cp "$kernel" "$work/boot/kernel"

hash=$(b2sum "$work/boot/kernel" | cut -d' ' -f1)
sed "s|^\( *path: boot():/boot/kernel\) *\$|\1#$hash|" "$config" > "$work/boot/limine/limine.conf"
if grep '^ *[a-z_]*path:' "$work/boot/limine/limine.conf" | grep -qv '#[0-9a-f]\{128\}$'; then
    echo "make_secure_iso: $config names a file that has no hash" >&2
    exit 1
fi

cp limine-binary/BOOTX64.EFI "$work/limine.efi"
./limine-binary/limine enroll-config --quiet "$work/limine.efi" \
    "$(b2sum "$work/boot/limine/limine.conf" | cut -d' ' -f1)"
sbsign --key "$keys/db.key" --cert "$keys/db.crt" --output "$work/EFI/BOOT/BOOTX64.EFI" "$work/limine.efi" 2> "$work/log" ||
    { cat "$work/log" >&2; exit 1; }
rm -f "$work/limine.efi" "$work/log"
sbverify --cert "$keys/db.crt" "$work/EFI/BOOT/BOOTX64.EFI" > /dev/null

# The EFI system partition: a small FAT file system with only Limine in it.
mformat -C -f 2880 -i "$work/boot/efi.img" ::
mmd -i "$work/boot/efi.img" ::/EFI ::/EFI/BOOT
mcopy -i "$work/boot/efi.img" "$work/EFI/BOOT/BOOTX64.EFI" ::/EFI/BOOT/
xorriso -as mkisofs -quiet -R -r -J --efi-boot boot/efi.img -efi-boot-part --efi-boot-image \
    --protective-msdos-label "$work" -o "$out"
