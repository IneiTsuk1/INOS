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
UNIT_LIBC := printf strtod scanf stdio malloc utf8 sha256 crypt string stdlib servicelist time inflate math getopt undo log
UNIT_CFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -DINOS_UNIT_TEST -Itests/unit -Iinclude \
               -ffunction-sections -fdata-sections -fno-omit-frame-pointer \
               -fsanitize=address,undefined -fno-sanitize-recover=undefined
UNIT_KERNEL_OBJECTS := $(patsubst %,build/unit/kernel/%.o,$(UNIT_KERNEL) kernel_stubs test_kernel_text test_partition test_fat_names test_rights test_usercopy test_rsa test_reserve test_log test_mix test_random test_driver test_cpupower test_aes test_intel_gpu intel_3d)
UNIT_LIBC_OBJECTS := $(patsubst %,build/unit/libc/%.o,$(UNIT_LIBC) test_libc test_url)
UNIT_HEADERS := $(wildcard tests/unit/*.h user/lib/*/*.h user/lib/libc/sys/*.h include/inos/*.h) $(KERNEL_HEADERS) Makefile mk/checks.mk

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

# $(call unit_lib,DIRECTORY): the same for the programs' library.
define unit_lib
build/unit/libc/%.o: $(1)/%.c $$(UNIT_HEADERS)
	@mkdir -p $$(dir $$@)
	$$(CC) $$(UNIT_CFLAGS) -ffreestanding -nostdlibinc $$(USER_INCLUDES) -c $$< -o $$@

endef
$(foreach d,$(USER_LIB_DIRS),$(eval $(call unit_lib,$(d))))

build/unit/libc/%.o: tests/unit/%.c user/apps/browser/url.c user/apps/browser/url.h $(UNIT_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(UNIT_CFLAGS) -ffreestanding -nostdlibinc $(USER_INCLUDES) -c $< -o $@

build/unit/unit.o: tests/unit/unit.c tests/unit/unit.h Makefile mk/checks.mk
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

build/unit/fstool-host.o: tests/fs/host.c tests/fs/fstool.h Makefile mk/checks.mk
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -c $< -o $@

build/unit/fstool: $(FSTOOL_OBJECTS) build/unit/fstool-host.o
	$(call link_unit,$(FSTOOL_OBJECTS),$@,build/unit/fstool-host.o)

LUKSTOOL_OBJECTS := $(patsubst %,build/unit/luks/%.o,tests/fs/lukstool user/commands/cryptdisk/luks user/commands/cryptdisk/hash \
                    user/commands/cryptdisk/argon2 user/commands/cryptdisk/json user/lib/system/mkext user/lib/libc/sha256 kernel/security/crypto/aes)

build/unit/luks/%.o: %.c tests/fs/fstool.h kernel/security/crypto/aes.h $(wildcard user/commands/cryptdisk/*.h) $(UNIT_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(UNIT_CFLAGS) -ffreestanding -nostdlibinc $(USER_INCLUDES) -c $< -o $@

build/unit/lukstool: $(LUKSTOOL_OBJECTS) build/unit/fstool-host.o
	$(call link_unit,$(LUKSTOOL_OBJECTS),$@,build/unit/fstool-host.o)

fstest: build/unit/fstool build/unit/lukstool
	python3 tests/fstest.py $(FSTESTFLAGS)

# Static analysis (item 79): what is new in it is an error.
analyze: kernel/drivers/console/font8x16.h kernel/drivers/console/font8x16_more.h kernel/module/module_key.h kernel/module/module_abi.h $(MBEDTLS)/.fetched third_party/lua/.fetched
	ANALYZE_CFLAGS="$(CFLAGS)" ANALYZE_USER_CFLAGS="$(USER_CFLAGS) -Ithird_party/lua" ANALYZE_TLS_CFLAGS='$(subst ',,$(TLS_CFLAGS))' tests/analyze.sh $(ANALYZE_FILES)
