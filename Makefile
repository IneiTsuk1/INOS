# inos. ./get-deps.sh first, then:
#   make            myos.iso, the kernel with its boot loader
#   make run        everything, in QEMU (run-hw: with USB and sound)
#   make test       the self-test and the hardware tests, no window
#   make unit       tests that need no machine; also check-docs and analyze
#   make usb.img    a stick for a real PC (docs/real-pc.md)

# ---- Tools ------------------------------------------------------------------
CC     := clang
LD     := ld.lld
AS     := nasm

.PHONY: run-hw all run debug test testdisks crashtest upgradecrashtest usbtest usbboottest gltest disktest fstest faultytest panictest selftest hwtest secureboottest stress bench bench-once storagetest syscall-docs check-docs abi unit analyze clean
all: myos.iso

# In this order: a file uses the variables of those before it.
include mk/downloads.mk mk/kernel.mk mk/programs.mk mk/images.mk mk/machine.mk mk/tests.mk mk/checks.mk

clean:
	rm -rf build myos.iso test.iso secure.iso usb.img usb.zip user/build kernel/module/module_key.h kernel/module/module_abi.h
