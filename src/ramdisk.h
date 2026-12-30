#pragma once
#include <stdbool.h>

/* A disk in memory, "ram0": a disk image that the boot loader read along with
   the kernel (module_path in limine.conf). It is there for a PC on which inos
   cannot read the disk or USB stick that it was started from: the firmware could.
   What is changed on it is gone when the machine is switched off. */

/* Did the boot loader bring one? */
bool ramdisk_there(void);

/* Make it a block device. False if there is none, or no memory for it. */
bool ramdisk_add(void);

/* Not needed: its memory is ordinary memory from now on. Not after ramdisk_add. */
void ramdisk_discard(void);
