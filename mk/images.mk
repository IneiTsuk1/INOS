# ---- Images: what a machine starts from, and its disks -----------------------

# $(call make_iso,CONFIG,ISO): a bootable CD image of the kernel, with
# CONFIG as its limine.conf. Works in its own folder, so two can be made at once.
define make_iso
	rm -rf $(2).root
	mkdir -p $(2).root/boot/limine $(2).root/EFI/BOOT
	cp build/kernel $(2).root/boot/kernel
	cp $(1) $(2).root/boot/limine/limine.conf
	cp limine-binary/limine-bios.sys limine-binary/limine-bios-cd.bin \
	   limine-binary/limine-uefi-cd.bin $(2).root/boot/limine/
	cp limine-binary/BOOTX64.EFI $(2).root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
	   -no-emul-boot -boot-load-size 4 -boot-info-table \
	   --efi-boot boot/limine/limine-uefi-cd.bin -efi-boot-part --efi-boot-image \
	   --protective-msdos-label $(2).root -o $(2)
	./limine-binary/limine bios-install $(2)
	rm -rf $(2).root
endef

myos.iso: build/kernel limine.conf
	$(call make_iso,limine.conf,$@)

# For UEFI with Secure Boot on: every step checks the next one, from the
# firmware to the kernel's modules (docs/secure-boot.md).
secure.iso: build/kernel limine.conf tools/make_secure_iso.sh $(KEYS)/db.key
	@if [ "$(DEMO_BUGS)" = 1 ]; then echo "secure.iso: not with DEMO_BUGS=1, which lets every program into the kernel"; exit 1; fi
	tools/make_secure_iso.sh build/kernel limine.conf $(KEYS) $@

# The same kernel, booted with "selftest" on its command line (make test).
test.iso: build/kernel tests/limine.conf
	$(call make_iso,tests/limine.conf,$@)

# HEAPDEBUG=1 with run, selftest or stress boots the same kernel with
# "heapdebug" on its command line: every kernel allocation is watched
# (kernel/mm/heap/heapdebug.h).
HEAPDEBUG ?= 0
ISO := $(if $(filter 1,$(HEAPDEBUG)),myos-heapdebug.iso,myos.iso)
TESTISO := $(if $(filter 1,$(HEAPDEBUG)),test-heapdebug.iso,test.iso)

build/limine-heapdebug.conf: limine.conf Makefile mk/images.mk
	@mkdir -p build
	sed '0,/^    path:.*/s//&\n    cmdline: heapdebug/; s/cmdline: recovery/& heapdebug/' $< > $@

build/test-heapdebug.conf: tests/limine.conf Makefile mk/images.mk
	@mkdir -p build
	sed 's/cmdline: selftest/& heapdebug/' $< > $@

myos-heapdebug.iso: build/kernel build/limine-heapdebug.conf
	$(call make_iso,build/limine-heapdebug.conf,$@)

test-heapdebug.iso: build/kernel build/test-heapdebug.conf
	$(call make_iso,build/test-heapdebug.conf,$@)

DISK_FILES := $(shell find disk -type f)
ROOT_FILES := $(shell find root -path root/tests -prune -o -type f -print)
TEST_ROOT_FILES := $(shell find root/tests -type f)

# inos changes only disks with a label of its own (docs/storage.md). Those that this
# Makefile made before it had one get it here, once; what is on them stays.
build/disks-marked:
	@mkdir -p build
	if test -f disk.img; then MTOOLS_SKIP_CHECK=1 mlabel -i disk.img ::INOS-DATA; fi
	if test -f build/usb.img; then $(TUNE2FS) -L inos-data 'build/usb.img?offset=1048576'; fi
	touch $@

disk.img: $(DISK_FILES) | build/disks-marked
	rm -f disk.img
	dd if=/dev/zero of=disk.img bs=1M count=64
	mkfs.fat -F 32 -s 1 -n INOS-DATA disk.img
	mcopy -s -i disk.img disk/* ::/

# mke2fs -d copies a folder into the new file system. We build the folder
# in build/root: everything in root/, plus the programs in /bin.
# If mke2fs is not on your PATH, run: make MKE2FS=/path/to/mke2fs
# -J adds a journal, as ext3 has (docs/storage.md); with 4 KiB blocks, the
# pages of a mapped file can be the block cache's own.
MKE2FS ?= mke2fs
# debugfs then gives every file inos's owner and mode (tools/disk_owners.py,
# item 71): it comes with mke2fs (e2fsprogs), from the same folder.
DEBUGFS ?= $(patsubst %mke2fs,%debugfs,$(MKE2FS))
E2FSCK ?= $(patsubst %mke2fs,%e2fsck,$(MKE2FS))
TUNE2FS ?= $(patsubst %mke2fs,%tune2fs,$(MKE2FS))

# They take a few seconds each, so they are kept.
WALLPAPERS := build/wallpapers/aurora.bmp build/wallpapers/day.bmp build/wallpapers/night.bmp
build/wallpapers/%.bmp: tools/make_wallpaper.py
	@mkdir -p build/wallpapers
	python3 tools/make_wallpaper.py $* $@

# $(call make_root,FOLDER[,SIZE]): the folder as the ext2 image that the rule makes.
define make_root
$(MKE2FS) -q -t ext2 -b 4096 -J size=4 -O ^dir_index -L inos-root -d $(1) $@ $(or $(2),64M)
	python3 tools/disk_owners.py $(1) > $(1).debugfs
	$(DEBUGFS) -w -f $(1).debugfs $@ > $(1).log 2>&1
	@if grep -q -i "error\|not found\|usage" $(1).log; then cat $(1).log; rm -f $@; exit 1; fi
endef

root.img: $(ROOT_FILES) $(USER_ELFS) $(APP_ELFS) $(APP_ICONS) build/catalogue/index $(wildcard user/apps/*/manifest) user/build/lua.elf third_party/dejavu/DejaVuSans.ttf $(CERTIFICATES)/mozilla.pem tools/make_icons.py $(WALLPAPERS) $(MODULES) $(DYNAMIC_LIBRARIES) $(LUA_MODULES)
	rm -rf build/root root.img
	mkdir -p build/root/bin build/root/tmp build/root/proc build/root/mnt build/root/dev \
	         build/root/root build/root/home/guest
	cp -r root/. build/root/
	rm -r build/root/tests
	for p in $(USER_PROGRAMS) lua; do cp user/build/$$p.elf build/root/bin/$$p; done
	mkdir -p $(addprefix build/root/apps/,$(APPS)) $(foreach home,root home/guest,$(addprefix build/root/$(home)/,Desktop Documents Downloads Music Pictures))
	for a in $(APPS); do cp user/apps/$$a/manifest build/root/apps/$$a/; done
	for a in $(patsubst user/build/apps/%.elf,%,$(APP_ELFS)); do \
	    cp user/build/apps/$$a.elf build/root/apps/$$a/app.elf; cp build/icons/$$a.bmp build/root/apps/$$a/icon.bmp; done
	mkdir -p build/root/etc/app-keys
	cp -r build/catalogue build/root/packages
	tools/app_repository.py public $(KEYS)/apps.key > build/root/etc/app-keys/inos.pub
	for a in $(APPS); do tools/app_repository.py id $(KEYS)/apps.key > build/root/apps/$$a/.signer; done
	mkdir -p build/root/lib/modules
	cp $(MODULES) build/root/lib/modules/
	mkdir -p build/root/lib/lua
	cp $(DYNAMIC_LIBRARIES) build/root/lib/
	cp $(LUA_MODULES) build/root/lib/lua/
	mkdir -p build/root/etc/certificates
	cp $(CERTIFICATES)/mozilla.pem build/root/etc/certificates/mozilla.pem
	mkdir -p build/root/sounds build/root/fonts build/root/icons
	mkdir -p build/root/pictures/wallpapers
	cp $(WALLPAPERS) build/root/pictures/wallpapers/
	python3 tools/make_icons.py build/root/icons
	cp third_party/dejavu/DejaVuSans.ttf third_party/dejavu/LICENSE build/root/fonts/
	python3 tools/make_wav.py build/root/sounds/tone.wav 440 0.5 44100 2
	python3 tools/make_wav.py build/root/sounds/mono.wav 660 0.3 22050 1
	$(call make_root,build/root)

# A USB stick that starts inos on a PC: write usb.img to it (docs/real-pc.md). It is
# all in one, with more room than root.img, and has root.img as well, to run
# from memory where inos cannot read the stick.
USB_ROOT_SIZE ?= 256M
build/usb-root.img: root.img
	rm -f $@
	$(call make_root,build/root,$(USB_ROOT_SIZE))

usb.img: build/kernel root.img build/usb-root.img usb/limine.conf usb/READ-ME.txt tools/make_usb_image.py tools/make_disk.py
	python3 tools/make_usb_image.py $@ build/kernel root.img build/usb-root.img limine-binary

# The same, small, to send to somebody. Programs that write sticks open it as it is.
usb.zip: usb.img
	rm -f $@
	python3 -c "import zipfile; zipfile.ZipFile('$@', 'w', zipfile.ZIP_DEFLATED).write('usb.img', 'inos-usb.img')"

# The same with the tests: root/tests as /tests, and user/tests in /bin.
testroot.img: root.img $(TEST_ROOT_FILES) $(TEST_ELFS) $(TEST_MODULES) $(TEST_LIBRARIES) build/test-packages/done
	rm -rf build/testroot $@
	cp -r build/root build/testroot
	cp -r root/tests build/testroot/tests
	mv build/testroot/tests/man/* build/testroot/man/
	rmdir build/testroot/tests/man
	for p in $(TEST_PROGRAMS); do cp user/build/tests/$$p.elf build/testroot/bin/$$p || exit 1; done
	mkdir -p build/testroot/tests/modules build/testroot/tests/lib
	cp -r build/test-packages build/testroot/tests/packages
	rm build/testroot/tests/packages/done
	cp $(TEST_MODULES) build/testroot/tests/modules/
	cp $(TEST_LIBRARIES) build/testroot/tests/lib/
	$(call make_root,build/testroot)
