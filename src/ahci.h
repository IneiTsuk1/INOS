#pragma once

/* AHCI (item 42): the standard SATA controller (QEMU's q35 machine has
   one built in, ICH9). Each SATA disk found is added as a block device
   "sda", "sdb", ... Returns how many. */
int ahci_init(void);
