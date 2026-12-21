#pragma once

/* NVMe (item 43): SSDs on PCI Express. Namespace 1 of each controller
   found is added as a block device "nvme0", "nvme1", ... Returns how
   many. */
int nvme_init(void);
