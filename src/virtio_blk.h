#pragma once

/* virtio-blk (item 44): QEMU's paravirtual disk, through the legacy
   ("transitional") PCI interface. Each disk found is added as a block
   device "vda", "vdb", ... Returns how many. */
int virtio_blk_init(void);
