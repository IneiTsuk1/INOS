#pragma once
#include <stdbool.h>

/* Switching the machine off and resetting it, the clean way: the file
   systems are synced first (item 50). Hardware details are in acpi.c. */

/* Listen for the ACPI power button: a press syncs the disks and switches
   the machine off, as `shutdown` does. False if there is no SCI. */
bool power_init(void);

/* Sync, then switch off through ACPI. Returns only if that failed. */
void power_off(void);

/* Sync, then reset: through the ACPI reset register if there is one,
   else the keyboard controller, else a triple fault. Never returns. */
__attribute__((noreturn)) void power_reboot(void);
