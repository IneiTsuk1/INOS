# ---- Self-test --------------------------------------------------------------
# Boots test.iso with no window; the kernel runs root/tests/selftest.sh and
# ends QEMU through the isa-debug-exit device. The disks are copies, so the
# test never changes root.img or disk.img. The log is kept in build/test.log.

# TESTCPUS=1 tests on one CPU, where other races show than on four; TESTDIR
# is where the disks and logs go, so that two runs can be at work at once.
TESTCPUS ?= 4
TESTDIR ?= build
# Whose test.iso and disks: another checkout's, when make bench compares.
BENCH_FROM ?= .

# More disks for the storage self-test, one per other disk driver, each
# holding the small ext2 file system build/part.img:
#   virtio-blk (vda): an MBR partition table, so it is vda1
#   AHCI (sda), on the q35 machine's own SATA controller: GPT, so sda1
#   NVMe (nvme0): no partition table, the file system fills the disk
#   USB (usb0), a stick on an xHCI controller: MBR, so usb0p1
# and two whose sectors are 4 KiB: NVMe (nvme1) with a GPT and an ext3 file
# system, build/part4k.img, and virtio-blk (vdb), all FAT32, build/fat4k.img.
TESTDISKFLAGS := -drive id=vd,file=$(TESTDIR)/test-vdisk.img,format=raw,if=none \
                 -device virtio-blk-pci,drive=vd,disable-legacy=off,disable-modern=on \
                 -drive id=sd,file=$(TESTDIR)/test-sdisk.img,format=raw,if=none \
                 -device ide-hd,drive=sd,bus=ide.0 \
                 -drive id=nv,file=$(TESTDIR)/test-ndisk.img,format=raw,if=none \
                 -device nvme,serial=inos0,drive=nv \
                 -device qemu-xhci,id=xhci \
                 -drive id=ud,file=$(TESTDIR)/test-udisk.img,format=raw,if=none \
                 -device usb-storage,bus=xhci.0,drive=ud \
                 -drive id=n4,file=$(TESTDIR)/test-n4disk.img,format=raw,if=none \
                 -device nvme,serial=inos1,drive=n4,logical_block_size=4096,physical_block_size=4096 \
                 -drive id=v4,file=$(TESTDIR)/test-v4disk.img,format=raw,if=none \
                 -device virtio-blk-pci,drive=v4,disable-legacy=off,disable-modern=on,logical_block_size=4096,physical_block_size=4096
# The hardware the drivers-and-hardware tests need (item 48-53): a USB
# keyboard and mouse on the same xHCI controller, and an HD Audio card
# whose output QEMU writes to $(TESTDIR)/test-audio.wav. Its microphone is a
# second codec, which hears silence: the wav audio device has no input.
TESTHWFLAGS := -device usb-kbd,bus=xhci.0,id=ukbd -device usb-mouse,bus=xhci.0,id=umouse \
               -device ich9-intel-hda -device hda-output,audiodev=snd0 \
               -audiodev none,id=snd1 -device hda-micro,audiodev=snd1
# With KVM=1 the machine runs on the PC's own CPU, through Linux's /dev/kvm.
# That is the only way QEMU has the local APIC timer's TSC-deadline mode:
# its emulated CPU has just the one-shot mode.
TESTCPU := $(QEMUCPU)
ifeq ($(KVM),1)
TESTCPU := $(TESTCPU),+tsc-deadline -accel kvm
endif
# (The first edu card is the kernel's, the second is for a driver in a module.)
TESTQEMUFLAGS := -M q35 $(IOMMUFLAGS) -cpu $(TESTCPU) -smp $(TESTCPUS) -vga $(VGA) -device edu -device edu \
                 -nic user,model=e1000e -m 256M -cdrom $(BENCH_FROM)/$(TESTISO) -serial stdio \
                 -display none -no-reboot -boot d \
                 -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
                 -device piix3-ide,id=piix \
                 -drive id=root,file=$(TESTDIR)/test-root.img,format=raw,if=none \
                 -device ide-hd,drive=root,bus=piix.0,unit=0 \
                 -drive id=disk,file=$(TESTDIR)/test-disk.img,format=raw,if=none \
                 -device ide-hd,drive=disk,bus=piix.0,unit=1 \
                 $(TESTDISKFLAGS) $(TESTHWFLAGS) \
                 -audiodev wav,id=snd0,path=$(TESTDIR)/test-audio.wav
# The hardware tests boot myos.iso (the normal shell) on the same disks.
# Most of them have the plain framebuffer; test_graphics_card adds the card.
HWQEMUFLAGS := -M q35 $(IOMMUFLAGS) -cpu $(TESTCPU) -smp $(TESTCPUS) -m 256M -cdrom myos.iso \
               -no-reboot -boot d -device piix3-ide,id=piix \
               -drive id=root,file=$(TESTDIR)/test-root.img,format=raw,if=none \
               -device ide-hd,drive=root,bus=piix.0,unit=0 \
               -drive id=disk,file=$(TESTDIR)/test-disk.img,format=raw,if=none \
               -device ide-hd,drive=disk,bus=piix.0,unit=1 \
               $(TESTDISKFLAGS) $(TESTHWFLAGS) -audiodev none,id=snd0

build/part.img: build/disks-marked
	rm -rf build/part && mkdir -p build/part
	echo "found on an extra disk" > build/part/hello.txt
	$(MKE2FS) -q -t ext2 -b 1024 -L inos-data -d build/part build/part.img 4M

# (4 KiB is the smallest block a disk with 4 KiB sectors can have.)
build/part4k.img: build/part.img
	$(MKE2FS) -q -t ext3 -b 4096 -J size=4 -L inos-data -d build/part $@ 12M

build/fat4k.img: build/part.img
	rm -f $@
	dd if=/dev/zero of=$@ bs=1M count=16 status=none
	mkfs.fat -F 32 -S 4096 -s 1 -n INOS-DATA $@ > /dev/null
	MTOOLS_SKIP_CHECK=1 mcopy -i $@ build/part/hello.txt ::/

TESTDISKIMAGES := build/part.img build/part4k.img build/fat4k.img

# $(call test_disks,SCRIPT): new copies of all the disks. With SCRIPT, that
# file is the self-test's script on them, instead of root/tests/selftest.sh.
define test_disks
	@mkdir -p $(TESTDIR)
	cp $(firstword $(wildcard $(BENCH_FROM)/testroot.img $(BENCH_FROM)/root.img)) $(TESTDIR)/test-root.img
	cp $(BENCH_FROM)/disk.img $(TESTDIR)/test-disk.img
	python3 tools/make_disk.py $(TESTDIR)/test-vdisk.img 8 mbr build/part.img
	python3 tools/make_disk.py $(TESTDIR)/test-sdisk.img 8 gpt build/part.img
	python3 tools/make_disk.py $(TESTDIR)/test-ndisk.img 4 none build/part.img
	python3 tools/make_disk.py $(TESTDIR)/test-udisk.img 8 mbr build/part.img
	python3 tools/make_disk.py $(TESTDIR)/test-n4disk.img 16 gpt build/part4k.img 4096
	cp build/fat4k.img $(TESTDIR)/test-v4disk.img
	rm -f $(TESTDIR)/test-audio.wav
	$(if $(1),$(DEBUGFS) -w -R "rm /tests/selftest.sh" $(TESTDIR)/test-root.img > /dev/null 2>&1)
	$(if $(1),$(DEBUGFS) -w -R "write $(1) /tests/selftest.sh" $(TESTDIR)/test-root.img > /dev/null 2>&1)
endef

testdisks: testroot.img disk.img $(TESTDISKIMAGES)
	$(call test_disks)

test: selftest hwtest

# The tests inside the machine, with no help from outside.
selftest: $(TESTISO) testroot.img disk.img $(TESTDISKIMAGES)
	$(call test_disks)
	./tests/run-selftest.sh $(TESTDIR)/test.log $(TESTQEMUFLAGS)
	@echo "Checking the FAT32 disk the test wrote to:"
	fsck.fat -n $(TESTDIR)/test-disk.img
	fsck.fat -n $(TESTDIR)/test-v4disk.img
	@echo "Checking the ext2 disk:"
	$(E2FSCK) -fn $(TESTDIR)/test-root.img
	@echo "Checking the sound the test played (tones of 440 and 660 Hz, and two at once):"
	python3 tests/check_audio.py $(TESTDIR)/test-audio.wav 440 660 1000+1540

# After the self-test, which leaves its disks for this one to find.
hwtest: myos.iso testroot.img disk.img $(TESTDISKIMAGES) | selftest
	@echo "Hardware tests with the host's help (serial, USB input, power button, reset):"
	cp testroot.img $(TESTDIR)/test-root.img
	python3 tests/hwtest.py $(HWQEMUFLAGS)

# Does secure.iso boot with Secure Boot on, and nothing else? Needs OVMF,
# sbsigntool and virt-fw-vars (python3-virt-firmware).
secureboottest: secure.iso myos.iso root.img
	python3 tests/secureboottest.py $(TESTDIR)/secureboot $(KEYS)

# Every kind of program at once for a minute, on every CPU, then no memory may
# be missing (item 76).
STRESS_SECONDS ?= 60
stress: $(TESTISO) testroot.img disk.img $(TESTDISKIMAGES)
	@mkdir -p $(TESTDIR)
	echo "run stress $(STRESS_SECONDS)" > $(TESTDIR)/stress.sh
	$(call test_disks,$(TESTDIR)/stress.sh)
	./tests/run-selftest.sh $(TESTDIR)/stress.log $(TESTQEMUFLAGS)

# How fast it is, and next to another version if BASE names a checkout of one
# that is built (item 77): make bench BASE=../inos-main
BENCH_RUNS ?= 5
bench: test.iso testroot.img disk.img $(TESTDISKIMAGES)
	python3 tests/benchmark.py build/bench $(BENCH_RUNS) $(BASE)

# One run, for tests/benchmark.py.
bench-once:
	$(call test_disks,tests/bench.sh)
	./tests/run-selftest.sh $(TESTDIR)/bench.log $(TESTQEMUFLAGS)

# Disks under load, after crashes, and damaged (item 92).
storagetest: myos.iso testroot.img disk.img $(TESTDISKIMAGES)
	$(call test_disks)
	python3 tests/storagetest.py $(TESTDIR) $(HWQEMUFLAGS)

# Noon, for tests that count free memory: at dusk the desktop's wallpaper starts to
# change, and that takes 4 MB which it keeps.
NOON := -rtc base=2026-12-25T12:00:00

# USB devices that are plugged in and pulled out, and hubs (item 52). ONLY="stick
# hubs" in the environment runs only those parts.
usbtest: myos.iso testroot.img disk.img $(TESTDISKIMAGES)
	$(call test_disks)
	for i in 1 2; do python3 tools/make_disk.py $(TESTDIR)/test-stick$$i.img 8 mbr build/part.img; done
	python3 tests/usbtest.py $(TESTDIR) $(HWQEMUFLAGS) $(NOON)

# inos beside other systems' disks: not a byte of them may change unless asked to. And
# encrypted disks. Needs ntfs-3g, exfatprogs and cryptsetup-bin.
build/root-name.conf: limine.conf Makefile mk/tests.mk
	@mkdir -p build
	sed '0,/^    path:.*/s//&\n    cmdline: root=vdb/' $< > $@

build/root-name.iso: build/kernel build/root-name.conf
	$(call make_iso,build/root-name.conf,$@)

disktest: myos.iso build/root-name.iso testroot.img build/unit/lukstool
	@mkdir -p $(TESTDIR)
	python3 tests/disktest.py $(TESTDIR) -M q35 $(IOMMUFLAGS) -cpu $(TESTCPU) -smp $(TESTCPUS) -m 256M \
	    -no-reboot -boot d -device piix3-ide,id=piix -device qemu-xhci,id=xhci

# usb.img, started as a PC would start it. Needs OVMF (the packages ovmf and ovmf-ia32).
usbboottest: usb.img myos.iso
	@mkdir -p $(TESTDIR)
	python3 tests/usbboottest.py $(TESTDIR)

# The graphics card with 3D. Its disks are only read: QEMU keeps the changes to itself.
gltest: myos.iso testroot.img
	@mkdir -p $(TESTDIR)
	python3 tests/gltest.py $(TESTDIR) -M q35 -cpu $(TESTCPU) -smp $(TESTCPUS) -m 256M -cdrom myos.iso -boot d \
	    -no-reboot -snapshot -nic none -device piix3-ide,id=piix \
	    -drive id=root,file=testroot.img,format=raw,if=none -device ide-hd,drive=root,bus=piix.0,unit=0

# Devices that lie: USB devices and disks played by a script (tests/faultytest.py).
faultytest: myos.iso testroot.img disk.img $(TESTDISKIMAGES)
	$(call test_disks)
	for i in 1 2; do python3 tools/make_disk.py $(TESTDIR)/test-stick$$i.img 8 mbr build/part.img; done
	python3 tests/faultytest.py $(TESTDIR) $(HWQEMUFLAGS) $(NOON)

# Every way the kernel can panic, and whether its last report is right (docs/panics.md).
panictest: myos.iso test.iso testroot.img
	python3 tests/panictest.py $(TESTDIR) $(MKE2FS) "$(TESTCPU)"

# Cuts the power at many moments and checks what is left (tests/crash.py).
crashtest: test.iso testroot.img
	MKE2FS=$(MKE2FS) python3 tests/crash.py build/crash $(CRASHES)

# The same in the middle of an upgrade of two apps (tests/upgradecrash.py).
upgradecrashtest: test.iso testroot.img
	python3 tests/upgradecrash.py build/upgradecrash $(CRASHES)
