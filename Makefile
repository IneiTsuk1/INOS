# ---- Tools ------------------------------------------------------------------
CC     := clang
LD     := ld.lld
AS     := nasm

# ---- The kernel's directories -------------------------------------------------
# Every directory below kernel/ that has a source file or a header, at most three
# deep: a new one is found by itself. A header is included by its name alone,
# whatever directory it is in, so no two may have the same name.
KERNEL_DIRS := $(patsubst %/,%,$(sort $(dir $(wildcard kernel/*/*.[ch] kernel/*/*/*.[ch] kernel/*/*/*/*.[ch]))))
KERNEL_SOURCES := $(wildcard $(addsuffix /*.c,$(KERNEL_DIRS)) $(addsuffix /*.asm,$(KERNEL_DIRS)))
KERNEL_HEADERS := $(wildcard $(addsuffix /*.h,$(KERNEL_DIRS)))
KERNEL_INCLUDES := $(addprefix -iquote ,$(KERNEL_DIRS))

# ---- Flags ------------------------------------------------------------------
CFLAGS := --target=x86_64-unknown-linux-gnu -std=gnu11 -O2 -g $(KERNEL_INCLUDES) -Iinclude \
          -Wall -Wextra \
          -ffreestanding -fstack-protector-strong \
          -mstack-protector-guard=tls -mstack-protector-guard-reg=gs \
          -mstack-protector-guard-offset=16 \
          -fno-stack-check -fstack-clash-protection -Wframe-larger-than=4096 \
          -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer \
          -fPIE -fvisibility=hidden -mno-red-zone \
          -mno-80387 -mno-mmx -mno-sse -mno-sse2
# The two deliberately buggy system calls of the exploit demo (step 39) are
# only built in with `make DEMO_BUGS=1` (item 74). The flag file makes a
# change of setting rebuild syscall.c.
DEMO_BUGS ?= 0
ifeq ($(DEMO_BUGS),1)
CFLAGS += -DINOS_DEMO_BUGS
endif

# `make UBSAN=1` builds a debug kernel that reports undefined behaviour
# while it runs (item 79; kernel/debug/ubsan.c). The self-test then fails if there
# was any. "function" is left out: it needs data in front of every function,
# which those written in assembly do not have.
UBSAN ?= 0
ifeq ($(UBSAN),1)
CFLAGS += -DINOS_UBSAN -fsanitize=undefined -fno-sanitize=function -Wno-frame-larger-than
endif

LDFLAGS := -nostdlib -pie --no-dynamic-linker -z text -z max-page-size=0x1000 -T linker.ld
ASFLAGS := -f elf64 -g -F dwarf

# ---- Files ------------------------------------------------------------------
# kernel/lib/string.c becomes build/obj/kernel/lib/string.c.o. The last one is the
# C library's SHA-256, for the kernel too (modsig.c).
OBJECTS := $(patsubst %,build/obj/%.o,$(KERNEL_SOURCES) user/lib/sha256.c)

.PHONY: run-hw all run debug test testdisks crashtest upgradecrashtest usbtest usbboottest gltest disktest fstest faultytest panictest selftest hwtest secureboottest stress bench bench-once storagetest syscall-docs check-docs abi unit analyze clean
all: myos.iso

# Objects depend on the Makefile too: a change of flags (such as -fPIE for
# KASLR) must not leave old objects behind that no longer link.
build/obj/%.c.o: %.c $(KERNEL_HEADERS) user/lib/sha256.h $(wildcard include/inos/*.h) Makefile build/ubsan.flag | kernel/core/limine.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

# The Limine boot protocol, downloaded too (get-deps.sh).
kernel/core/limine.h:
	curl -fL --retry 5 -o $@ https://raw.githubusercontent.com/Limine-Bootloader/limine-protocol/trunk/include/limine.h

# The 8x16 font (item 64) is downloaded, not kept in git: made here when
# it is missing, so an older checkout builds without running get-deps.sh.
FONT_URL := https://raw.githubusercontent.com/fcambus/spleen/2.1.0/spleen-8x16.bdf
kernel/drivers/console/font8x16.h:
	@mkdir -p build
	curl -fL -o build/spleen-8x16.bdf $(FONT_URL)
	python3 tools/bdf_to_c.py build/spleen-8x16.bdf $@ font8x16
	rm -f build/spleen-8x16.bdf

# The same font's other characters (é, ─, Ж ...), for programs.
kernel/drivers/console/font8x16_more.h:
	@mkdir -p build
	curl -fL -o build/spleen-more.bdf $(FONT_URL)
	python3 tools/bdf_to_c.py build/spleen-more.bdf $@ font8x16_more more
	rm -f build/spleen-more.bdf

# DejaVu Sans, the desktop's smooth font (user/lib/font.c), from its
# authors' release.
DEJAVU_URL := https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_2_37/dejavu-sans-ttf-2.37.zip
DEJAVU_SHA := 5c6e497a2f36552cb5ffb112c413a6af39c0f3c47653662b90b4fa6499822fd7
third_party/dejavu/DejaVuSans.ttf:
	@mkdir -p build third_party/dejavu
	curl -fL -o build/dejavu.zip $(DEJAVU_URL)
	echo "$(DEJAVU_SHA)  build/dejavu.zip" | sha256sum -c -
	python3 -c "import zipfile; z = zipfile.ZipFile('build/dejavu.zip'); [open('third_party/dejavu/' + n.split('/')[-1], 'wb').write(z.read(n)) for n in z.namelist() if n.endswith(('LICENSE', 'DejaVuSans.ttf'))]"
	rm -f build/dejavu.zip

build/obj/kernel/drivers/console/font.c.o build/obj/kernel/drivers/console/console.c.o build/obj/kernel/drivers/graphics/gfx.c.o: kernel/drivers/console/font8x16.h

build/demo_bugs.flag: FORCE
	@mkdir -p build
	@echo $(DEMO_BUGS) | cmp -s - $@ || echo $(DEMO_BUGS) > $@

build/obj/kernel/syscall/syscall.c.o: build/demo_bugs.flag

# The same for the UBSan kernel, which every object is part of.
build/ubsan.flag: FORCE
	@mkdir -p build
	@echo $(UBSAN) | cmp -s - $@ || echo $(UBSAN) > $@

.PHONY: FORCE
FORCE:

# ---- Keys and kernel modules (docs/modules.md, docs/secure-boot.md) ----------
# Private keys, which are not in git: made here the first time.
KEYS ?= keys
$(KEYS)/module.key:
	tools/make_keys.sh $(KEYS) module

$(KEYS)/db.key:
	tools/make_keys.sh $(KEYS) secureboot

# The public key that modules are checked with. Only written when it is
# another one (KEYS=DIR), as the flag files above.
kernel/module/module_key.h: $(KEYS)/module.key FORCE
	@mkdir -p build
	@tools/sign_module.py header $< > build/module_key.h
	@cmp -s build/module_key.h $@ || cp build/module_key.h $@

# A module works with one kernel only: it knows the kernel's structs. So both
# get a number made of the headers and the flags, and it has to be the same.
MODULE_CFLAGS := $(filter-out -g -fsanitize=% -fno-sanitize=%,$(CFLAGS)) \
                 -fno-asynchronous-unwind-tables -include kernel/module/module_hidden.h
MODULE_HEADERS := $(sort $(filter-out kernel/module/module_key.h kernel/module/module_abi.h kernel/drivers/console/font8x16.h kernel/drivers/console/font8x16_more.h kernel/core/limine.h,$(KERNEL_HEADERS)) \
                  $(wildcard include/inos/*.h))
kernel/module/module_abi.h: $(MODULE_HEADERS) Makefile FORCE
	@mkdir -p build
	@abi=$$( (echo "$(MODULE_CFLAGS)"; $(CC) --version | head -n 1; cat $(MODULE_HEADERS)) | sha256sum | cut -c1-16); \
	printf '/* Made by the Makefile from the kernel headers and flags (module.h). */\n#pragma once\n#define MODULE_ABI "inos-%s"\n' $$abi > build/module_abi.h
	@cmp -s build/module_abi.h $@ || cp build/module_abi.h $@

build/obj/kernel/module/module.c.o build/obj/kernel/module/kexports.c.o build/obj/kernel/fs/devfs/procfs.c.o build/obj/kernel/syscall/sys_security.c.o build/obj/kernel/core/main.c.o: kernel/module/module_abi.h
build/obj/kernel/module/modsig.c.o: kernel/module/module_key.h

# modules/NAME.c becomes /lib/modules/NAME.ko, and tests/modules/ is for moduletest.
MODULES := $(patsubst modules/%.c,build/modules/%.ko,$(wildcard modules/*.c))
TEST_MODULES := $(patsubst tests/modules/%.c,build/modules/tests/%.ko,$(wildcard tests/modules/*.c)) \
                build/modules/tests/otherkey.ko

build/modules/%.o: modules/%.c $(MODULE_HEADERS) kernel/module/module_abi.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(MODULE_CFLAGS) -c $< -o $@

build/modules/tests/%.o: tests/modules/%.c $(MODULE_HEADERS) kernel/module/module_abi.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(MODULE_CFLAGS) -c $< -o $@

# (kernel/module/module_key.h changes when the key is another one.)
build/modules/%.ko: build/modules/%.o kernel/module/module_key.h tools/sign_module.py
	tools/sign_module.py sign $(KEYS)/module.key $< $@

# The same module, signed by a stranger.
build/modules/tests/otherkey.ko: build/modules/uuid.o tools/sign_module.py
	@mkdir -p $(dir $@)
	rm -rf build/other-keys && tools/make_keys.sh build/other-keys module
	tools/sign_module.py sign build/other-keys/module.key $< $@

.SECONDARY: $(MODULES:.ko=.o) $(TEST_MODULES:.ko=.o)

build/obj/%.asm.o: %.asm Makefile
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

build/kernel: $(OBJECTS) linker.ld
	$(LD) $(LDFLAGS) $(OBJECTS) -o $@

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

# IOMMU=1 gives the machine an IOMMU (kernel/drivers/iommu/vtd.c): devices then reach only the
# memory that drivers give them. More of its options: IOMMU=aw-bits=48,caching-mode=on
IOMMU ?=
comma := ,
IOMMUFLAGS := $(if $(IOMMU),-device intel-iommu$(if $(filter-out 1,$(IOMMU)),$(comma)$(IOMMU)))

# HEAPDEBUG=1 with run, selftest or stress boots the same kernel with
# "heapdebug" on its command line: every kernel allocation is watched
# (kernel/mm/heap/heapdebug.h).
HEAPDEBUG ?= 0
ISO := $(if $(filter 1,$(HEAPDEBUG)),myos-heapdebug.iso,myos.iso)
TESTISO := $(if $(filter 1,$(HEAPDEBUG)),test-heapdebug.iso,test.iso)

build/limine-heapdebug.conf: limine.conf Makefile
	@mkdir -p build
	sed '0,/^    path:.*/s//&\n    cmdline: heapdebug/; s/cmdline: recovery/& heapdebug/' $< > $@

build/test-heapdebug.conf: tests/limine.conf Makefile
	@mkdir -p build
	sed 's/cmdline: selftest/& heapdebug/' $< > $@

myos-heapdebug.iso: build/kernel build/limine-heapdebug.conf
	$(call make_iso,build/limine-heapdebug.conf,$@)

test-heapdebug.iso: build/kernel build/test-heapdebug.conf
	$(call make_iso,build/test-heapdebug.conf,$@)

# Two disks on one IDE channel:
#   disk 0 (master): root.img, a 64 MiB ext2 image of root/ plus the programs
#   disk 1 (slave):  disk.img, the 64 MiB FAT32 image of disk/ from step 12
# TESTS=1 runs inos with testroot.img, which also has the test programs.
ROOTIMG := $(if $(filter 1,$(TESTS)),testroot.img,root.img)
DISKFLAGS := -device piix3-ide,id=piix \
             -drive id=root,file=$(ROOTIMG),format=raw,if=none \
             -device ide-hd,drive=root,bus=piix.0,unit=0 \
             -drive id=disk,file=disk.img,format=raw,if=none \
             -device ide-hd,drive=disk,bus=piix.0,unit=1
# The network card, on QEMU's built-in "user" network (step 46). UDP sent
# to port 5555 on your PC goes on to port 7 here (step 48), and TCP to
# port 8080 on your PC goes to port 80 here (step 49).
NIC := -nic user,model=e1000e,hostfwd=udp::5555-:7,hostfwd=tcp::8080-:80
# The CPU QEMU plays. AVX=0 leaves AVX out, as on an old machine: the kernel
# then saves programs' registers with FXSAVE instead of XSAVE (fpu.c).
# xsaveopt is for QEMU 8.2: with xsave but not xsaveopt, its emulator hangs on
# the instruction that sets CR4.OSXSAVE.
AVX ?= 1
QEMUCPU := qemu64,+smep,+smap,+rdrand,+fsgsbase$(if $(filter 1,$(AVX)),$(comma)+xsave$(comma)+xsaveopt$(comma)+avx$(comma)+avx2)
# The graphics card: virtio, which inos has a driver for (docs/graphics.md), or
# std, a plain framebuffer that the CPU draws on.
# GL=1: virtio's with 3D, which QEMU shows with OpenGL in a window.
# FULL=1: on the whole monitor, in its own size. RES=1920x1080: a window of that size.
# Both need QEMU's SDL window: the GTK one tells the card its own small size when it
# opens, whatever we asked for.
VGA ?= virtio
GLCARD := $(filter 1,$(GL))
SIZED := $(strip $(RES) $(filter 1,$(FULL)))
RESFLAGS := $(if $(RES),$(comma)xres=$(word 1,$(subst x, ,$(RES)))$(comma)yres=$(word 2,$(subst x, ,$(RES))))
VGAFLAGS := $(if $(GLCARD)$(SIZED),-vga none -device virtio-vga$(if $(GLCARD),-gl)$(RESFLAGS) \
                -display $(if $(SIZED),sdl,gtk)$(if $(GLCARD),$(comma)gl=on)$(if $(filter 1,$(FULL)), -full-screen),-vga $(VGA))
QEMUFLAGS := -M q35 $(IOMMUFLAGS) -cpu $(QEMUCPU) -smp 4 $(VGAFLAGS) -device edu $(NIC) -m 256M -cdrom $(ISO) -serial stdio -no-reboot -boot d $(DISKFLAGS)

# ---- User programs ----------------------------------------------------------
# Each user/NAME.c becomes a separate program, user/build/NAME.elf, linked
# with start.c and the C library in user/lib (libc.h). Each function is in
# its own section, and --gc-sections drops the ones a program never calls.
# They go on the ext2 disk as /bin/NAME.
# Programs may use floating point (item 66): the kernel saves their x87,
# SSE and AVX state when it switches threads (fpu.c). -nostdlibinc keeps the
# host's /usr/include out: every header comes from user/lib (or is one of
# the compiler's own, such as stdint.h and float.h).
# Stack canaries (item 73): the guard is the global __stack_chk_guard in
# user/lib/ssp.c, which _start fills with random bytes.
# For the debugger (docs/debugger.md): which line each piece of code is from, in
# the form that user/debug/symbols.c reads, and frame pointers, which show who
# called whom. The compiler's folder stays out of the files.
USER_DEBUG := -gline-tables-only -gdwarf-4 -fdebug-compilation-dir=. \
              -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer
# Code that the linker leaves out keeps its lines, at an address that says so.
USER_LD = $(LD) -nostdlib -static -pie --no-dynamic-linker -z text --gc-sections -T user/linker.ld \
          -z dead-reloc-in-nonalloc=.debug_line=0xffffffffffffffff
USER_CFLAGS := --target=x86_64-unknown-none-elf -std=gnu11 -O2 -Wall -Wextra \
               -ffreestanding -fstack-protector-strong -mstack-protector-guard=global \
               -fPIE -nostdlibinc $(USER_DEBUG) \
               -ffunction-sections -fdata-sections -Iuser -Iuser/lib -Iuser/tls -Iinclude
USER_PROGRAMS := $(filter-out start start_dynamic,$(basename $(notdir $(wildcard user/*.c))))
USER_ELFS := $(patsubst %,user/build/%.elf,$(USER_PROGRAMS))
# Tests, benchmarks and examples: user/tests/NAME.c. They are in /bin of
# testroot.img, and not of root.img.
TEST_PROGRAMS := $(basename $(notdir $(wildcard user/tests/*.c)))
TEST_ELFS := $(patsubst %,user/build/tests/%.elf,$(TEST_PROGRAMS))
USER_HEADERS := kernel/drivers/console/font8x16.h kernel/drivers/console/font8x16_more.h user/tls/stream.h $(wildcard user/*.h) $(wildcard user/lib/*.h) $(wildcard user/lib/sys/*.h) $(wildcard include/inos/*.h)
# A program too big for one file has a directory: user/desktop/*.c make /bin/desktop.
DESKTOP_OBJECTS := $(patsubst user/desktop/%.c,user/build/desktop/%.o,$(wildcard user/desktop/*.c))
USER_ELFS += user/build/desktop.elf
# The same for user/app/*.c, /bin/app.
APP_PROGRAM_OBJECTS := $(patsubst user/app/%.c,user/build/app/%.o,$(wildcard user/app/*.c))
USER_ELFS += user/build/app.elf
# And user/debug/*.c, /bin/debug.
DEBUG_OBJECTS := $(patsubst user/debug/%.c,user/build/debug/%.o,$(wildcard user/debug/*.c))
USER_ELFS += user/build/debug.elf
# And user/cryptdisk/*.c, /bin/cryptdisk.
CRYPTDISK_OBJECTS := $(patsubst user/cryptdisk/%.c,user/build/cryptdisk/%.o,$(wildcard user/cryptdisk/*.c)) user/build/cryptdisk/aes.o
USER_ELFS += user/build/cryptdisk.elf
# And user/settings/*.c, /bin/settings.
SETTINGS_OBJECTS := $(patsubst user/settings/%.c,user/build/settings/%.o,$(wildcard user/settings/*.c))
USER_ELFS += user/build/settings.elf
LIBC_OBJECTS := $(patsubst user/lib/%.c,user/build/lib/%.o,$(wildcard user/lib/*.c)) user/build/lib/rsa.o
# As an archive: a program gets the files that it needs, and their lines, not all.
LIBC := user/build/libc.a

# TLS, for https (docs/tls.md): Mbed TLS 4.1, whose branch gets fixes until March
# 2029, as one archive with user/tls/*.c, which is all that programs see of it.
# Programs that do not use it get nothing of it. For a newer version: change
# the number and the checksum, and add what the linker then misses to the list.
MBEDTLS_VERSION := 4.1.2
MBEDTLS_URL := https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$(MBEDTLS_VERSION)/mbedtls-$(MBEDTLS_VERSION).tar.bz2
MBEDTLS_SHA := 392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126
MBEDTLS_FILES := $(addprefix tf-psa-crypto/drivers/builtin/src/,aes aesni bignum bignum_core block_cipher chacha20 \
                chachapoly ecdsa ecp ecp_curves gcm poly1305 psa_crypto_aead psa_crypto_cipher psa_crypto_ecp \
                psa_crypto_hash psa_crypto_mac psa_crypto_rsa psa_util_internal rsa rsa_alt_helpers sha256 sha512) \
                $(addprefix tf-psa-crypto/utilities/,asn1parse asn1write base64 constant_time oid) \
                $(addprefix tf-psa-crypto/extras/,md pk pk_ecc pk_rsa pk_wrap pkparse) \
                $(addprefix tf-psa-crypto/platform/,platform_util threading) \
                $(addprefix tf-psa-crypto/core/,psa_crypto psa_crypto_client psa_crypto_driver_wrappers_no_static \
                psa_crypto_slot_management psa_util) \
                $(addprefix library/,ssl_ciphersuites ssl_client ssl_msg ssl_tls ssl_tls12_client ssl_tls13_client \
                ssl_tls13_generic ssl_tls13_keys x509 x509_crt x509_oid)
MBEDTLS_PARTS := LICENSE include library tf-psa-crypto/include tf-psa-crypto/core tf-psa-crypto/dispatch tf-psa-crypto/extras \
                 tf-psa-crypto/platform tf-psa-crypto/utilities tf-psa-crypto/drivers/builtin
MBEDTLS := third_party/mbedtls-$(MBEDTLS_VERSION)
$(MBEDTLS)/.fetched:
	mkdir -p third_party
	curl -fsSL --retry 5 -o $(MBEDTLS).tar.bz2 $(MBEDTLS_URL)
	echo "$(MBEDTLS_SHA)  $(MBEDTLS).tar.bz2" | sha256sum -c -
	tar -xjf $(MBEDTLS).tar.bz2 -C third_party $(addprefix mbedtls-$(MBEDTLS_VERSION)/,$(MBEDTLS_PARTS))
	touch $@

# The authorities that vouch for web sites: Mozilla's list, as the Python package
# certifi carries it. /etc/certificates/mozilla.pem on the disk.
CERTIFI_VERSION := 2026.11.20
CERTIFI_URL := https://files.pythonhosted.org/packages/6d/39/5eec3296860b94ac20bb8ed807725b88f6adfab3f343df592afd975f5f86/certifi-2026.11.20-py3-none-any.whl
CERTIFI_SHA := 7422df25243767b9877031a2248cb14d09ddac9beee846f4cef3d5c9191d488f
CERTIFICATES := third_party/certificates-$(CERTIFI_VERSION)
$(CERTIFICATES)/mozilla.pem:
	mkdir -p $(CERTIFICATES)
	curl -fsSL --retry 5 -o $(CERTIFICATES)/certifi.zip $(CERTIFI_URL)
	echo "$(CERTIFI_SHA)  $(CERTIFICATES)/certifi.zip" | sha256sum -c -
	python3 -c "import zipfile; z = zipfile.ZipFile('$(CERTIFICATES)/certifi.zip'); [open('$(CERTIFICATES)/' + to, 'wb').write(z.read(n)) for end, to in (('licenses/LICENSE', 'LICENSE'), ('certifi/cacert.pem', 'mozilla.pem')) for n in z.namelist() if n.endswith(end)]"

.PHONY: tls-sources
tls-sources: $(MBEDTLS)/.fetched $(CERTIFICATES)/mozilla.pem

TLS_CFLAGS := $(USER_CFLAGS) '-DMBEDTLS_CONFIG_FILE="mbedtls_inos.h"' '-DTF_PSA_CRYPTO_CONFIG_FILE="crypto_inos.h"' \
              $(addprefix -isystem $(MBEDTLS)/,include tf-psa-crypto/include tf-psa-crypto/drivers/builtin/include)
MBEDTLS_CFLAGS := $(TLS_CFLAGS) -w $(addprefix -I$(MBEDTLS)/,library tf-psa-crypto/core tf-psa-crypto/dispatch \
                  tf-psa-crypto/extras tf-psa-crypto/platform tf-psa-crypto/utilities \
                  tf-psa-crypto/drivers/builtin/src)
TLS_OBJECTS := $(patsubst user/tls/%.c,user/build/tls/%.o,$(wildcard user/tls/*.c)) \
               $(patsubst %,user/build/tls/mbedtls/%.o,$(MBEDTLS_FILES))
TLS_LIBRARY := user/build/libtls.a

user/build/tls/mbedtls/%.o: $(MBEDTLS)/.fetched $(wildcard user/tls/*_inos.h) $(USER_HEADERS) Makefile
	@mkdir -p $(dir $@)
	$(CC) $(MBEDTLS_CFLAGS) -c $(MBEDTLS)/$*.c -o $@

user/build/tls/%.o: user/tls/%.c $(MBEDTLS)/.fetched $(wildcard user/tls/*.h) $(USER_HEADERS) Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TLS_CFLAGS) -c $< -o $@

$(LIBC): $(LIBC_OBJECTS)
	ar rcs $@ $(LIBC_OBJECTS)

$(TLS_LIBRARY): $(TLS_OBJECTS)
	ar rcs $@ $(TLS_OBJECTS)

# Shared libraries (docs/shared-libraries.md). /lib/ld-inos.so is the dynamic
# linker and /lib/libinos.so the C library, from the same sources as libc.a. Only
# the programs in DYNAMIC_PROGRAMS, and lua, use them; all others stay in one file.
# They have the linker's own layout, with what a dynamic linker looks for.
# Each segment gets pages of its own in the file, so that all programs share them.
# -fno-plt: calls go straight to the library, which is also easier to debug.
SHARED_CFLAGS = $(USER_CFLAGS) -fPIC -fno-plt -fno-asynchronous-unwind-tables
SHARED_LD = $(LD) -nostdlib -z text -z now -z relro -z separate-loadable-segments --hash-style=gnu --gc-sections -T user/shared.ld \
            -z dead-reloc-in-nonalloc=.debug_line=0xffffffffffffffff
DYNAMIC_PROGRAMS := tests/dltest
DYNAMIC_ELFS := $(patsubst %,user/build/%.elf,$(DYNAMIC_PROGRAMS) lua)
SHARED_LIBC_OBJECTS := $(patsubst user/build/lib/%,user/build/shared/lib/%,$(LIBC_OBJECTS))
LD_OBJECTS := $(patsubst user/ld/%.c,user/build/ld/%.o,$(wildcard user/ld/*.c))

user/build/shared/lib/%.o: user/lib/%.c $(USER_HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -c $< -o $@

user/build/shared/lib/rsa.o: kernel/security/crypto/rsa.c kernel/security/crypto/rsa.h $(USER_HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -c $< -o $@

user/build/libinos.so: $(SHARED_LIBC_OBJECTS) user/shared.ld
	$(SHARED_LD) -shared -Bsymbolic-functions -soname libinos.so $(SHARED_LIBC_OBJECTS) -o $@

# Before it has relocated itself and set the canary, it can check none; its string
# functions come from the C library and stay its own.
user/build/ld/%.o: user/ld/%.c user/ld/ld.h $(USER_HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -fno-stack-protector -fvisibility=hidden -c $< -o $@

user/build/ld-inos.so: $(LD_OBJECTS) $(LIBC) user/shared.ld
	$(SHARED_LD) -shared -Bsymbolic -e _start -soname ld-inos.so --exclude-libs ALL $(LD_OBJECTS) $(LIBC) -o $@

user/build/start_dynamic.o: user/start_dynamic.c Makefile
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -c $< -o $@

# A program of its own rule, not the one for static programs below.
DYNAMIC_LINK = $(SHARED_LD) -pie --dynamic-linker=/lib/ld-inos.so user/build/start_dynamic.o
DYNAMIC_LIBRARIES := user/build/libinos.so user/build/ld-inos.so
$(DYNAMIC_ELFS): user/build/%.elf: user/build/%.o user/build/start_dynamic.o $(DYNAMIC_LIBRARIES) user/shared.ld
	$(DYNAMIC_LINK) $(DYNAMIC_FLAGS) $< $(DYNAMIC_LIBRARIES) -o $@
$(patsubst %,user/build/%.o,$(DYNAMIC_PROGRAMS) lua): USER_CFLAGS += -fno-plt -fno-asynchronous-unwind-tables

# Lua's C modules use the functions of the program that loads them, and so does a library of dltest's.
user/build/lua.elf user/build/tests/dltest.elf: DYNAMIC_FLAGS := --export-dynamic

# Libraries that programs open with dlopen: Lua's modules (user/lua/NAME.c, which
# becomes /lib/lua/NAME.so), and those of dltest (tests/shared, in /tests/lib).
LUA_MODULES := $(patsubst user/lua/%.c,user/build/shared/lua/%.so,$(wildcard user/lua/*.c))
TEST_LIBRARIES := $(patsubst tests/shared/%.c,user/build/shared/tests/%.so,$(wildcard tests/shared/*.c))
user/build/shared/lua/%.o: user/lua/%.c $(USER_HEADERS) third_party/lua/.fetched Makefile
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -Ithird_party/lua -c $< -o $@
user/build/shared/tests/%.o: tests/shared/%.c $(USER_HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -c $< -o $@
# With all others that the rule needs: a library may need more libraries.
user/build/shared/%.so: user/build/shared/%.o user/build/libinos.so user/shared.ld
	$(SHARED_LD) -shared -soname $(@F) $< $(filter %.so,$^) -o $@
user/build/shared/tests/first.so: user/build/shared/tests/second.so
user/build/shared/tests/first.so: SHARED_LD += -rpath '$$ORIGIN'
.SECONDARY: $(LUA_MODULES:.so=.o) $(TEST_LIBRARIES:.so=.o)

user/build/start.o: user/start.c $(USER_HEADERS) Makefile
	@mkdir -p user/build
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/lib/%.o: user/lib/%.c $(USER_HEADERS) Makefile
	@mkdir -p user/build/lib
	$(CC) $(USER_CFLAGS) -c $< -o $@

# The kernel's RSA, for programs too (user/lib/appsign.c).
user/build/lib/rsa.o: kernel/security/crypto/rsa.c kernel/security/crypto/rsa.h $(USER_HEADERS) Makefile
	@mkdir -p user/build/lib
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/cryptdisk/aes.o: kernel/security/crypto/aes.c kernel/security/crypto/aes.h Makefile
	@mkdir -p user/build/cryptdisk
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/desktop/%.o: user/desktop/%.c $(wildcard user/desktop/*.h) $(USER_HEADERS) Makefile
	@mkdir -p user/build/desktop
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/desktop.elf: $(DESKTOP_OBJECTS) user/build/start.o $(LIBC) user/linker.ld
	$(USER_LD) user/build/start.o $(DESKTOP_OBJECTS) $(LIBC) -o $@

user/build/debug/%.o: user/debug/%.c user/debug/debug.h $(USER_HEADERS) Makefile
	@mkdir -p user/build/debug
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/cryptdisk/%.o: user/cryptdisk/%.c $(wildcard user/cryptdisk/*.h) kernel/security/crypto/aes.h $(USER_HEADERS) Makefile
	@mkdir -p user/build/cryptdisk
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/cryptdisk.elf: $(CRYPTDISK_OBJECTS) user/build/start.o $(LIBC) user/linker.ld
	$(USER_LD) user/build/start.o $(CRYPTDISK_OBJECTS) $(LIBC) -o $@

user/build/debug.elf: $(DEBUG_OBJECTS) user/build/start.o $(LIBC) user/linker.ld
	$(USER_LD) user/build/start.o $(DEBUG_OBJECTS) $(LIBC) -o $@

user/build/settings/%.o: user/settings/%.c user/settings/pages.h $(USER_HEADERS) Makefile
	@mkdir -p user/build/settings
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/settings.elf: $(SETTINGS_OBJECTS) user/build/start.o $(LIBC) user/linker.ld
	$(USER_LD) user/build/start.o $(SETTINGS_OBJECTS) $(LIBC) -o $@

user/build/app/%.o: user/app/%.c user/app/app.h $(USER_HEADERS) Makefile
	@mkdir -p user/build/app
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/app.elf: $(APP_PROGRAM_OBJECTS) user/build/start.o $(LIBC) $(TLS_LIBRARY) user/linker.ld
	$(USER_LD) user/build/start.o $(APP_PROGRAM_OBJECTS) $(LIBC) $(TLS_LIBRARY) -o $@

# Apps (docs/apps.md): user/apps/NAME/*.c make user/build/apps/NAME.elf, which
# goes on the disk as /apps/NAME/app.elf, with the manifest and an icon beside
# it. One without .c files is a manifest for a program in /bin. Those in
# user/packages are made the same way, but come as packages that can be installed.
APPS := $(notdir $(patsubst %/,%,$(wildcard user/apps/*/)))
APP_ELFS := $(patsubst %,user/build/apps/%.elf,$(notdir $(patsubst %/main.c,%,$(wildcard user/apps/*/main.c))))
PACKAGES := $(notdir $(patsubst %/,%,$(wildcard user/packages/*/)))
PACKAGE_FILES := $(patsubst %,build/packages/%.app,$(PACKAGES))
APP_ICONS := $(patsubst user/build/apps/%.elf,build/icons/%.bmp,$(APP_ELFS))
APP_OBJECTS = $(patsubst user/%.c,user/build/%.o,$(wildcard user/apps/$(1)/*.c user/packages/$(1)/*.c))

user/build/apps/%.o: user/apps/%.c $(wildcard user/apps/*/*.h) $(USER_HEADERS) Makefile
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/packages/%.o: user/packages/%.c $(wildcard user/packages/*/*.h) $(USER_HEADERS) Makefile
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

.SECONDEXPANSION:
$(APP_ELFS) $(patsubst %,user/build/apps/%.elf,$(PACKAGES)): user/build/apps/%.elf: $$(call APP_OBJECTS,%) user/build/start.o $(LIBC) $(TLS_LIBRARY) user/linker.ld
	$(USER_LD) user/build/start.o $(call APP_OBJECTS,$*) $(LIBC) $(TLS_LIBRARY) -o $@

build/packages/%.app: user/build/apps/%.elf build/icons/%.bmp user/packages/%/manifest
	rm -rf build/packages/$* && mkdir -p build/packages/$*
	cp user/packages/$*/manifest build/packages/$*/manifest
	cp user/build/apps/$*.elf build/packages/$*/app.elf
	cp build/icons/$*.bmp build/packages/$*/icon.bmp
	chmod 755 build/packages/$*/app.elf
	tar --format=ustar --owner=0 --group=0 -C build/packages -cf $@ $*

# Signed, with the key that every inos built here trusts (docs/packages.md), and
# in a catalogue: /packages on the disk.
$(KEYS)/apps.key:
	tools/make_keys.sh $(KEYS) apps

build/catalogue/index: $(PACKAGE_FILES) $(KEYS)/apps.key tools/app_repository.py tools/sign_module.py
	rm -rf build/catalogue && mkdir -p build/catalogue
	for p in $(PACKAGES); do tools/app_repository.py sign $(KEYS)/apps.key build/packages/$$p.app build/catalogue/$$p.app || exit 1; done
	tools/app_repository.py index $(KEYS)/apps.key build/catalogue

# What packagetest installs: /tests/packages on the disk, with a key of its own.
build/test-packages/done: tests/make_packages.py tools/app_repository.py tools/make_keys.sh user/build/cat.elf
	rm -rf build/test-packages build/test-package-keys
	python3 tests/make_packages.py build/test-packages build/test-package-keys user/build/cat.elf
	touch $@

build/icons/%.bmp: tools/make_icons.py
	@mkdir -p build/icons
	python3 tools/make_icons.py --app $* $@

user/build/%.o: user/%.c $(USER_HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# Lua 5.4 (item 70): a real program on this C library, as /bin/lua. Its
# source comes from Lua's GitHub mirror, as one archive, the first time (get-deps.sh does
# it too) into third_party/lua, and builds as one file, onelua.c.
LUA_VERSION := v5.4.7
LUA_URL := https://github.com/lua/lua/archive/refs/tags/$(LUA_VERSION).tar.gz
LUA_FILES := onelua.c lua.c lprefix.h lua.h luaconf.h lualib.h lauxlib.h \
             lapi.c lcode.c lctype.c ldebug.c ldo.c ldump.c lfunc.c lgc.c llex.c lmem.c \
             lobject.c lopcodes.c lparser.c lstate.c lstring.c ltable.c ltm.c lundump.c \
             lvm.c lzio.c lauxlib.c lbaselib.c lcorolib.c ldblib.c liolib.c lmathlib.c \
             loadlib.c loslib.c lstrlib.c ltablib.c lutf8lib.c linit.c \
             lapi.h lcode.h lctype.h ldebug.h ldo.h lfunc.h lgc.h ljumptab.h llex.h \
             llimits.h lmem.h lobject.h lopcodes.h lopnames.h lparser.h lstate.h \
             lstring.h ltable.h ltm.h lundump.h lvm.h lzio.h
third_party/lua/.fetched:
	rm -rf third_party/lua.part
	mkdir -p third_party/lua.part
	curl -fsSL --retry 5 -o third_party/lua.part/lua.tar.gz $(LUA_URL)
	tar -xzf third_party/lua.part/lua.tar.gz -C third_party/lua.part --strip-components=1 \
	    $(addprefix lua-$(LUA_VERSION:v%=%)/,$(LUA_FILES))
	rm third_party/lua.part/lua.tar.gz
	rm -rf third_party/lua
	mv third_party/lua.part third_party/lua
	touch $@

# LUA_USE_POSIX: io.popen, os.tmpname with mkstemp, and so on, all of
# which the C library has.
user/build/lua.o: third_party/lua/.fetched $(USER_HEADERS) Makefile
	@mkdir -p user/build
	$(CC) $(USER_CFLAGS) -Wno-unused-parameter -DLUA_USE_POSIX -DLUA_USE_DLOPEN \
	    '-DLUA_CPATH_DEFAULT="/lib/lua/?.so;./?.so"' -c third_party/lua/onelua.c -o $@

user/build/%.elf: user/build/%.o user/build/start.o $(LIBC) $(TLS_LIBRARY) user/linker.ld
	$(USER_LD) user/build/start.o $< $(LIBC) $(TLS_LIBRARY) -o $@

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
	for p in $(USER_PROGRAMS) app debug desktop settings cryptdisk lua; do cp user/build/$$p.elf build/root/bin/$$p; done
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

run: $(ISO) $(ROOTIMG) disk.img
	qemu-system-x86_64 $(QEMUFLAGS)

# The same, plus the hardware docs/hardware.md describes: a USB keyboard,
# mouse and stick (build/usb.img, made once) on an xHCI controller, and an
# Intel HD Audio card playing through QEMU's default audio output.
run-hw: $(ISO) $(ROOTIMG) disk.img build/part.img | build/disks-marked
	test -f build/usb.img || python3 tools/make_disk.py build/usb.img 8 mbr build/part.img
	qemu-system-x86_64 $(QEMUFLAGS) -device qemu-xhci,id=xhci \
		-device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
		-drive id=usbstick,file=build/usb.img,format=raw,if=none \
		-device usb-storage,bus=xhci.0,drive=usbstick \
		-device ich9-intel-hda -device hda-duplex

debug: $(ISO) $(ROOTIMG) disk.img
	qemu-system-x86_64 $(QEMUFLAGS) -d int,cpu_reset -no-shutdown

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
build/root-name.conf: limine.conf Makefile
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

# ---- Checks that need no QEMU -------------------------------------------------
# docs/syscall-table.md is made from the headers and the kernel (item 80), and
# docs/syscalls.md must have every call.
syscall-docs:
	python3 tools/syscall_docs.py

check-docs:
	python3 tools/syscall_docs.py check
	python3 tools/abi.py check

# Record what is new in the system call ABI (docs/abi.md), in kernel/syscall/abi_check.c.
abi:
	python3 tools/abi.py

# The unit tests (item 78): code that needs no machine, built for this
# computer with the address and undefined-behaviour sanitizers, and run. Two
# programs, because the kernel and the C library both have a memcpy. Their
# symbols get "inos_" in front, so they do not replace the host's own.
UNIT_KERNEL := rsa path match vars string print partition manifest caps perm usercopy reserve klog log mix chacha driver devguard iommu cpupower aes intel_gpu intel_render drawing
UNIT_LIBC := printf strtod scanf malloc utf8 sha256 crypt string stdlib servicelist time inflate math getopt undo log
UNIT_CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -DINOS_UNIT_TEST -Itests/unit -Iinclude \
               -ffunction-sections -fdata-sections -fno-omit-frame-pointer \
               -fsanitize=address,undefined -fno-sanitize-recover=undefined
UNIT_KERNEL_OBJECTS := $(patsubst %,build/unit/kernel/%.o,$(UNIT_KERNEL) kernel_stubs test_kernel_text test_partition test_fat_names test_rights test_usercopy test_rsa test_reserve test_log test_mix test_random test_driver test_cpupower test_aes test_intel_gpu intel_3d)
UNIT_LIBC_OBJECTS := $(patsubst %,build/unit/libc/%.o,$(UNIT_LIBC) test_libc test_url)
UNIT_HEADERS := $(wildcard tests/unit/*.h user/lib/*.h user/lib/sys/*.h include/inos/*.h) $(KERNEL_HEADERS) Makefile

# $(call unit_kernel,DIRECTORY): how the kernel's files in it are built for this computer.
define unit_kernel
build/unit/kernel/%.o: $(1)/%.c $$(UNIT_HEADERS)
	@mkdir -p $$(dir $$@)
	$$(CC) $$(UNIT_CFLAGS) -ffreestanding $$(KERNEL_INCLUDES) -c $$< -o $$@

endef
$(foreach d,$(KERNEL_DIRS),$(eval $(call unit_kernel,$(d))))

build/unit/kernel/%.o: tests/unit/%.c kernel/fs/fat/fat.c $(UNIT_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(UNIT_CFLAGS) -ffreestanding $(KERNEL_INCLUDES) -c $< -o $@

build/unit/libc/%.o: user/lib/%.c $(UNIT_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(UNIT_CFLAGS) -ffreestanding -nostdlibinc -Iuser -Iuser/lib -c $< -o $@

build/unit/libc/%.o: tests/unit/%.c user/apps/browser/url.c user/apps/browser/url.h $(UNIT_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(UNIT_CFLAGS) -ffreestanding -nostdlibinc -Iuser -Iuser/lib -c $< -o $@

build/unit/unit.o: tests/unit/unit.c tests/unit/unit.h Makefile
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -c $< -o $@

# $(call link_unit,OBJECTS,PROGRAM[,HOST-OBJECT]): what the objects define gets the prefix,
# also where they use it; what is left over comes from the host. What no
# test calls may need functions that are not here (the disk's, for one): a
# test that did call one would jump to address 0, and be stopped there.
define link_unit
	ld.lld -r $(1) -o $(2).all.o
	nm --defined-only -g $(2).all.o | awk '$$3 !~ /^(__asan|__odr|__ubsan|asan)/ { print $$3, "inos_" $$3 }' > $(2).names
	objcopy --redefine-syms=$(2).names $(2).all.o $(2).o
	$(CC) -fsanitize=address,undefined -fuse-ld=lld -no-pie -Wl,--gc-sections -Wl,--unresolved-symbols=ignore-all $(2).o $(or $(3),build/unit/unit.o) -lm -o $(2)
endef

build/unit/test-kernel: $(UNIT_KERNEL_OBJECTS) build/unit/unit.o
	$(call link_unit,$(UNIT_KERNEL_OBJECTS),$@)

build/unit/test-libc: $(UNIT_LIBC_OBJECTS) build/unit/unit.o
	$(call link_unit,$(UNIT_LIBC_OBJECTS),$@)

unit: build/unit/test-kernel build/unit/test-libc
	build/unit/test-kernel
	build/unit/test-libc

# The file systems of other computers, run here on disks that their own tools made
# (tests/fstest.py). It mounts those, so it asks for root's rights with sudo.
FSTOOL_OBJECTS := $(patsubst %,build/unit/kernel/%.o,fstool ext4 ntfs exfat fsprobe path string)

build/unit/kernel/fstool.o: tests/fs/fstool.c tests/fs/fstool.h kernel/arch/x86_64/platform/rtc.c $(UNIT_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(UNIT_CFLAGS) -ffreestanding $(KERNEL_INCLUDES) -c $< -o $@

build/unit/fstool-host.o: tests/fs/host.c tests/fs/fstool.h Makefile
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -c $< -o $@

build/unit/fstool: $(FSTOOL_OBJECTS) build/unit/fstool-host.o
	$(call link_unit,$(FSTOOL_OBJECTS),$@,build/unit/fstool-host.o)

LUKSTOOL_OBJECTS := $(patsubst %,build/unit/luks/%.o,tests/fs/lukstool user/cryptdisk/luks user/cryptdisk/hash \
                    user/cryptdisk/argon2 user/cryptdisk/json user/lib/mkext user/lib/sha256 kernel/security/crypto/aes)

build/unit/luks/%.o: %.c tests/fs/fstool.h kernel/security/crypto/aes.h $(wildcard user/cryptdisk/*.h) $(UNIT_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(UNIT_CFLAGS) -ffreestanding -nostdlibinc -Iuser -Iuser/lib -c $< -o $@

build/unit/lukstool: $(LUKSTOOL_OBJECTS) build/unit/fstool-host.o
	$(call link_unit,$(LUKSTOOL_OBJECTS),$@,build/unit/fstool-host.o)

fstest: build/unit/fstool build/unit/lukstool
	python3 tests/fstest.py $(FSTESTFLAGS)

# Static analysis (item 79): what is new in it is an error.
analyze: kernel/drivers/console/font8x16.h kernel/drivers/console/font8x16_more.h kernel/module/module_key.h kernel/module/module_abi.h $(MBEDTLS)/.fetched third_party/lua/.fetched
	ANALYZE_CFLAGS="$(CFLAGS)" ANALYZE_USER_CFLAGS="$(USER_CFLAGS) -Ithird_party/lua" ANALYZE_TLS_CFLAGS='$(subst ',,$(TLS_CFLAGS))' tests/analyze.sh $(ANALYZE_FILES)
clean:
	rm -rf build myos.iso test.iso secure.iso usb.img usb.zip user/build kernel/module/module_key.h kernel/module/module_abi.h
