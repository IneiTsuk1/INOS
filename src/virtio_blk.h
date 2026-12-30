#pragma once

/* virtio-blk (item 44): QEMU's paravirtual disk, through the legacy
   ("transitional") PCI interface. Each disk found is added as a block
   device "vda", "vdb", ... */
struct driver;
extern const struct driver virtio_blk_driver;
