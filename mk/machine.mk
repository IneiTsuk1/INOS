# ---- QEMU's machine, and running inos in it -----------------------------------

# IOMMU=1 gives the machine an IOMMU (kernel/drivers/iommu/vtd.c): devices then reach only the
# memory that drivers give them. More of its options: IOMMU=aw-bits=48,caching-mode=on
IOMMU ?=
comma := ,
IOMMUFLAGS := $(if $(IOMMU),-device intel-iommu$(if $(filter-out 1,$(IOMMU)),$(comma)$(IOMMU)))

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
