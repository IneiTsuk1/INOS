# inos. ./get-deps.sh first, then:
#   make            myos.iso, the kernel with its boot loader
#   make run        everything, in QEMU (run-hw: with USB and sound)
#   make test       the self-test and the hardware tests, no window
#   make unit       tests that need no machine; also check-docs and analyze
#   make usb.img    a stick for a real PC (docs/real-pc.md)
# docs/building.md has the rest, and the options.

# ---- Tools ------------------------------------------------------------------
CC     := clang
LD     := ld.lld
AS     := nasm
# With each NAME.o the compiler writes NAME.d: which headers it read (-MP: and that one
# which is gone is no error). They are read at the end, so no rule names headers, except
# those that are downloaded or made: these must be there before the first compile, and
# stand behind a '|', which asks for no more than that.
DEPFLAGS := -MMD -MP

.PHONY: run-hw all run debug test testdisks crashtest upgradecrashtest usbtest usbboottest gltest disktest fstest faultytest panictest selftest hwtest secureboottest stress bench bench-once storagetest syscall-docs check-docs abi unit analyze clean
all: myos.iso

# In this order: a file uses the variables of those before it.
include mk/downloads.mk mk/kernel.mk mk/programs.mk mk/images.mk mk/machine.mk mk/tests.mk mk/checks.mk

-include $(shell find build/obj build/modules build/unit user/build -name '*.d' 2> /dev/null)

# Keep what is made on the way to something else, such as a program's object.
.SECONDARY:

clean:
	rm -rf build myos.iso myos-heapdebug.iso test.iso test-heapdebug.iso secure.iso usb.img usb.zip user/build kernel/module/module_key.h kernel/module/module_abi.h
