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
OBJECTS := $(patsubst %,build/obj/%.o,$(KERNEL_SOURCES) user/lib/libc/sha256.c)

# Objects depend on the Makefile too: a change of flags (such as -fPIE for
# KASLR) must not leave old objects behind that no longer link.
build/obj/%.c.o: %.c $(KERNEL_HEADERS) user/lib/libc/sha256.h $(wildcard include/inos/*.h) Makefile mk/kernel.mk build/ubsan.flag | kernel/core/limine.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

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
kernel/module/module_abi.h: $(MODULE_HEADERS) Makefile mk/kernel.mk FORCE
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

build/modules/%.o: modules/%.c $(MODULE_HEADERS) kernel/module/module_abi.h Makefile mk/kernel.mk
	@mkdir -p $(dir $@)
	$(CC) $(MODULE_CFLAGS) -c $< -o $@

build/modules/tests/%.o: tests/modules/%.c $(MODULE_HEADERS) kernel/module/module_abi.h Makefile mk/kernel.mk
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

build/obj/%.asm.o: %.asm Makefile mk/kernel.mk
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

build/kernel: $(OBJECTS) linker.ld
	$(LD) $(LDFLAGS) $(OBJECTS) -o $@
