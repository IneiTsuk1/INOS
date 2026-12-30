#pragma once
#include "driver.h"

/* QEMU's graphics card (-vga virtio, or virtio-vga-gl). docs/graphics.md. */
extern const struct driver virtio_gpu_driver;
