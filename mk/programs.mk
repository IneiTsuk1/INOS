# ---- User programs ----------------------------------------------------------
# The programs are in groups: user/commands, user/desktop and user/services. In
# each, NAME.c is a program, and so is a folder NAME with a main.c, for one too
# big for one file. It becomes user/build/NAME.elf, linked with start.c and the
# library in user/lib (libc.h), and goes on the ext2 disk as /bin/NAME. Each function
# is in its own section, and --gc-sections drops the ones a program never calls.
# Programs may use floating point (item 66): the kernel saves their x87,
# SSE and AVX state when it switches threads (fpu.c). -nostdlibinc keeps the
# host's /usr/include out: every header comes from user/lib (or is one of
# the compiler's own, such as stdint.h and float.h).
# Stack canaries (item 73): the guard is the global __stack_chk_guard in
# user/lib/libc/ssp.c, which _start fills with random bytes.
# The library has three parts: libc (C and POSIX), system (what inos has besides), and
# ui (windows and drawing). Each builds on those before it (docs/userland.md).
USER_LIB_DIRS := $(addprefix user/lib/,libc system ui)
USER_INCLUDES := $(addprefix -I,$(USER_LIB_DIRS))
# For the debugger (docs/debugger.md): which line each piece of code is from, in
# the form that user/commands/debug/symbols.c reads, and frame pointers, which show who
# called whom. The compiler's folder stays out of the files.
USER_DEBUG := -gline-tables-only -gdwarf-4 -fdebug-compilation-dir=. \
              -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer
# Code that the linker leaves out keeps its lines, at an address that says so.
USER_LD = $(LD) -nostdlib -static -pie --no-dynamic-linker -z text --gc-sections -T user/linker.ld \
          -z dead-reloc-in-nonalloc=.debug_line=0xffffffffffffffff
USER_CFLAGS := --target=x86_64-unknown-none-elf -std=gnu11 -O2 -Wall -Wextra \
               -ffreestanding -fstack-protector-strong -mstack-protector-guard=global \
               -fPIE -nostdlibinc $(USER_DEBUG) \
               -ffunction-sections -fdata-sections $(USER_INCLUDES) -Iuser/tls -Iinclude
PROGRAM_GROUPS := commands desktop services
USER_PROGRAMS := $(sort $(foreach g,$(PROGRAM_GROUPS),$(patsubst user/$(g)/%.c,%,$(wildcard user/$(g)/*.c)) \
                                                      $(patsubst user/$(g)/%/main.c,%,$(wildcard user/$(g)/*/main.c))))
USER_ELFS := $(patsubst %,user/build/%.elf,$(USER_PROGRAMS))
# $(call PROGRAM_OBJECTS,NAME): what the program is made of; cryptdisk has the kernel's AES too.
PROGRAM_OBJECTS = $(patsubst user/%.c,user/build/%.o,$(foreach g,$(PROGRAM_GROUPS),$(wildcard user/$(g)/$(1).c user/$(g)/$(1)/*.c))) \
                  $(if $(filter cryptdisk,$(1)),user/build/aes.o)
# Tests, benchmarks and examples: user/tests/NAME.c. They are in /bin of
# testroot.img, and not of root.img.
TEST_PROGRAMS := $(basename $(notdir $(wildcard user/tests/*.c)))
TEST_ELFS := $(patsubst %,user/build/tests/%.elf,$(TEST_PROGRAMS))
USER_HEADERS := kernel/drivers/console/font8x16.h kernel/drivers/console/font8x16_more.h user/tls/stream.h \
                $(wildcard user/lib/*/*.h user/lib/libc/sys/*.h include/inos/*.h)
# The headers that the files of one program share.
PROGRAM_HEADERS := $(wildcard $(patsubst %,user/%/*/*.h,$(PROGRAM_GROUPS) apps packages) user/tests/*.h) kernel/security/crypto/aes.h
LIBC_OBJECTS := $(patsubst user/lib/%.c,user/build/lib/%.o,$(wildcard user/lib/*/*.c)) user/build/lib/rsa.o
# As an archive: a program gets the files that it needs, and their lines, not all.
LIBC := user/build/libc.a

TLS_CFLAGS := $(USER_CFLAGS) '-DMBEDTLS_CONFIG_FILE="mbedtls_inos.h"' '-DTF_PSA_CRYPTO_CONFIG_FILE="crypto_inos.h"' \
              $(addprefix -isystem $(MBEDTLS)/,include tf-psa-crypto/include tf-psa-crypto/drivers/builtin/include)
MBEDTLS_CFLAGS := $(TLS_CFLAGS) -w $(addprefix -I$(MBEDTLS)/,library tf-psa-crypto/core tf-psa-crypto/dispatch \
                  tf-psa-crypto/extras tf-psa-crypto/platform tf-psa-crypto/utilities \
                  tf-psa-crypto/drivers/builtin/src)
TLS_OBJECTS := $(patsubst user/tls/%.c,user/build/tls/%.o,$(wildcard user/tls/*.c)) \
               $(patsubst %,user/build/tls/mbedtls/%.o,$(MBEDTLS_FILES))
TLS_LIBRARY := user/build/libtls.a

user/build/tls/mbedtls/%.o: $(MBEDTLS)/.fetched $(wildcard user/tls/*_inos.h) $(USER_HEADERS) Makefile mk/programs.mk
	@mkdir -p $(dir $@)
	$(CC) $(MBEDTLS_CFLAGS) -c $(MBEDTLS)/$*.c -o $@

user/build/tls/%.o: user/tls/%.c $(MBEDTLS)/.fetched $(wildcard user/tls/*.h) $(USER_HEADERS) Makefile mk/programs.mk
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

user/build/shared/lib/%.o: user/lib/%.c $(USER_HEADERS) Makefile mk/programs.mk
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -c $< -o $@

user/build/shared/lib/rsa.o: kernel/security/crypto/rsa.c kernel/security/crypto/rsa.h $(USER_HEADERS) Makefile mk/programs.mk
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -c $< -o $@

user/build/libinos.so: $(SHARED_LIBC_OBJECTS) user/shared.ld
	$(SHARED_LD) -shared -Bsymbolic-functions -soname libinos.so $(SHARED_LIBC_OBJECTS) -o $@

# Before it has relocated itself and set the canary, it can check none; its string
# functions come from the C library and stay its own.
user/build/ld/%.o: user/ld/%.c user/ld/ld.h $(USER_HEADERS) Makefile mk/programs.mk
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -fno-stack-protector -fvisibility=hidden -c $< -o $@

user/build/ld-inos.so: $(LD_OBJECTS) $(LIBC) user/shared.ld
	$(SHARED_LD) -shared -Bsymbolic -e _start -soname ld-inos.so --exclude-libs ALL $(LD_OBJECTS) $(LIBC) -o $@

user/build/start_dynamic.o: user/start_dynamic.c Makefile mk/programs.mk
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -c $< -o $@

# A program of its own rule, not the one for static programs below.
DYNAMIC_LINK = $(SHARED_LD) -pie --dynamic-linker=/lib/ld-inos.so user/build/start_dynamic.o
DYNAMIC_LIBRARIES := user/build/libinos.so user/build/ld-inos.so
# $(call DYNAMIC_OBJECTS,NAME): of a program in a group, of tests/NAME, or lua.
DYNAMIC_OBJECTS = $(or $(strip $(call PROGRAM_OBJECTS,$(1))),user/build/$(1).o)
.SECONDEXPANSION:
$(DYNAMIC_ELFS): user/build/%.elf: $$(call DYNAMIC_OBJECTS,%) user/build/start_dynamic.o $(DYNAMIC_LIBRARIES) user/shared.ld
	$(DYNAMIC_LINK) $(DYNAMIC_FLAGS) $(call DYNAMIC_OBJECTS,$*) $(DYNAMIC_LIBRARIES) -o $@
$(foreach p,$(DYNAMIC_PROGRAMS) lua,$(call DYNAMIC_OBJECTS,$(p))): USER_CFLAGS += -fno-plt -fno-asynchronous-unwind-tables

# Lua's C modules use the functions of the program that loads them, and so does a library of dltest's.
user/build/lua.elf user/build/tests/dltest.elf: DYNAMIC_FLAGS := --export-dynamic

# Libraries that programs open with dlopen: Lua's modules (user/lua/NAME.c, which
# becomes /lib/lua/NAME.so), and those of dltest (tests/shared, in /tests/lib).
LUA_MODULES := $(patsubst user/lua/%.c,user/build/shared/lua/%.so,$(wildcard user/lua/*.c))
TEST_LIBRARIES := $(patsubst tests/shared/%.c,user/build/shared/tests/%.so,$(wildcard tests/shared/*.c))
user/build/shared/lua/%.o: user/lua/%.c $(USER_HEADERS) third_party/lua/.fetched Makefile mk/programs.mk
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -Ithird_party/lua -c $< -o $@
user/build/shared/tests/%.o: tests/shared/%.c $(USER_HEADERS) Makefile mk/programs.mk
	@mkdir -p $(@D)
	$(CC) $(SHARED_CFLAGS) -c $< -o $@
# With all others that the rule needs: a library may need more libraries.
user/build/shared/%.so: user/build/shared/%.o user/build/libinos.so user/shared.ld
	$(SHARED_LD) -shared -soname $(@F) $< $(filter %.so,$^) -o $@
user/build/shared/tests/first.so: user/build/shared/tests/second.so
user/build/shared/tests/first.so: SHARED_LD += -rpath '$$ORIGIN'
.SECONDARY: $(LUA_MODULES:.so=.o) $(TEST_LIBRARIES:.so=.o)

# The kernel's RSA, for programs too (user/lib/system/appsign.c).
user/build/lib/rsa.o: kernel/security/crypto/rsa.c kernel/security/crypto/rsa.h $(USER_HEADERS) Makefile mk/programs.mk
	@mkdir -p user/build/lib
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/build/aes.o: kernel/security/crypto/aes.c kernel/security/crypto/aes.h Makefile mk/programs.mk
	@mkdir -p user/build
	$(CC) $(USER_CFLAGS) -c $< -o $@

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

$(APP_ELFS) $(patsubst %,user/build/apps/%.elf,$(PACKAGES)): user/build/apps/%.elf: $$(call APP_OBJECTS,%) user/build/start.o $(LIBC) $(TLS_LIBRARY) user/linker.ld
	$(USER_LD) user/build/start.o $(call APP_OBJECTS,$*) $(LIBC) $(TLS_LIBRARY) -o $@

$(filter-out $(DYNAMIC_ELFS),$(USER_ELFS)): user/build/%.elf: $$(call PROGRAM_OBJECTS,%) user/build/start.o $(LIBC) $(TLS_LIBRARY) user/linker.ld
	$(USER_LD) user/build/start.o $(call PROGRAM_OBJECTS,$*) $(LIBC) $(TLS_LIBRARY) -o $@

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

# Everything in user/ that has no rule of its own above.
user/build/%.o: user/%.c $(PROGRAM_HEADERS) $(USER_HEADERS) Makefile mk/programs.mk
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# LUA_USE_POSIX: io.popen, os.tmpname with mkstemp, and so on, all of
# which the C library has.
user/build/lua.o: third_party/lua/.fetched $(USER_HEADERS) Makefile mk/programs.mk
	@mkdir -p user/build
	$(CC) $(USER_CFLAGS) -Wno-unused-parameter -DLUA_USE_POSIX -DLUA_USE_DLOPEN \
	    '-DLUA_CPATH_DEFAULT="/lib/lua/?.so;./?.so"' -c third_party/lua/onelua.c -o $@

user/build/%.elf: user/build/%.o user/build/start.o $(LIBC) $(TLS_LIBRARY) user/linker.ld
	$(USER_LD) user/build/start.o $< $(LIBC) $(TLS_LIBRARY) -o $@
