/* The drivers that are built into the kernel. A new one gets a line here; in
   which order they are started matters within a class (disks get their letters
   that way), and between two that are for the same device. */
#include <stddef.h>
#include "driver.h"
#include "ahci.h"
#include "ata.h"
#include "e1000e.h"
#include "edu.h"
#include "hda.h"
#include "intel_gpu.h"
#include "nvme.h"
#include "usb.h"
#include "virtio_blk.h"
#include "virtio_gpu.h"

const struct driver *const driver_table[] = {
    &edu_driver,
    &virtio_gpu_driver,
    &intel_gpu_driver,
    &e1000e_driver,
    &hda_driver,
    &ata_driver,                        /* "ata0", "ata1" */
    &virtio_blk_driver,                 /* "vda", ...  */
    &ahci_driver,                       /* "sda", ...  */
    &nvme_driver,                       /* "nvme0", ... */
    &xhci_driver,
    NULL,
};
