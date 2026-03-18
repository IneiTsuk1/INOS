# ===========================
# inoS Kernel Build System
# ===========================

# Toolchain config
PREFIX	?= /usr/opt/cross
TARGET 	?= i686-elf

# Toolchain
CC 		:= $(PREFIX)/bin/$(TARGET)-gcc
AS 		:= nasm
LD 		:= $(PREFIX)/bin/$(TARGET)-ld
GRUB_MK := grub-mkrescue
QEMU	:= qemu-system-i386

# Directories
SRC_DIR 	:= .
BUILD 		:= build
ISO_DIR 	:= $(BUILD)/iso
KERNEL 		:= $(BUILD)/kernel
ISO 		:= $(BUILD)/MyOs.iso

# Flags
CCFLAGS_RELEASE := -ffreestanding -O2 -Wall -Wextra -fno-stack-protector -fno-builtin -I$(SRC_DIR)/include
CCFLAGS_DEBUG 	:= -ffreestanding -O0 -g -Wall -Wextra -fno-stack-protector -g -fno-builtin -I$(SRC_DIR)/include

CCFLAGS := $(CCFLAGS_RELEASE)
ASFLAGS := -f elf32
LDFLAGS := -T $(SRC_DIR)/arch/x86_32/linker.ld -nostdlib

# Source Files
ASM_SRC := $(shell find $(SRC_DIR)/arch/x86_32 -name "*.s")
CC_SRC 	:= $(shell find $(SRC_DIR) -name "*.c" -not -path "./build/*")

# OBJ Files
ASM_OBJ := $(patsubst $(SRC_DIR)/%.s,$(BUILD)/%.o,$(ASM_SRC))
CC_OBJ 	:= $(patsubst $(SRC_DIR)/%.c,$(BUILD)/%.o,$(CC_SRC))
OBJ 	:= $(ASM_OBJ) $(CC_OBJ)

# Default target
all: $(ISO)

# ASM Build
$(BUILD)/%.o: $(SRC_DIR)/%.s
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

# C Build
$(BUILD)/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CCFLAGS) -c $< -o $@

# Link Kernel
$(KERNEL): $(OBJ)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -o $@ $^

# Make ISO
$(ISO): $(KERNEL)
	@mkdir -p $(ISO_DIR)/boot/grub
	cp $(KERNEL) $(ISO_DIR)/boot/kernel

	@printf 'menuentry "MyOs" {\n\
    multiboot /boot/kernel\n\
    boot\n\
	}\n' > $(ISO_DIR)/boot/grub/grub.cfg

	$(GRUB_MK) -o $(ISO) $(ISO_DIR)

# Run using QEMU
.PHONY: run
run: $(ISO)
	$(QEMU) -cdrom $(ISO)

# Run using QEMU and gdb
.PHONY: debug
debug: 
	$(MAKE) clean
	$(MAKE) CCFLAGS="$(CCFLAGS_DEBUG)" run 

# Open dbg
.PHONY: dbg
dbg: $(ISO)
	$(QEMU) -s -S -cdrom $(ISO) &
	gdb $(KERNEL) -ex "target remote :1234"

# Clean build files
.PHONY: clean
clean:
	rm -rf $(BUILD)