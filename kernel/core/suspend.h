#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Sleep (docs/power.md): the programs stand still, the screen is black and the
   CPUs do as little as they can, until someone presses a key. This is "suspend
   to idle": memory, devices and the network stay on, so nothing has to be
   started again. It is not ACPI's S3, which needs a driver for the graphics
   card to get the picture back. */

/* Sleep until a key, a mouse button or the power button is pressed, or
   something comes on the serial port; or for `ms`, if that is not 0. Returns 0
   after that; -EBUSY if the machine sleeps already, or a program could not be
   stopped. The disks are synced first, for if the power goes. */
int suspend(uint64_t ms);

bool suspend_active(void);

/* For the drivers of keyboards and the like, also from an interrupt: `what` was
   pressed. True if the machine sleeps, or is about to: then this wakes it up,
   and means nothing else. */
bool suspend_input(const char *what);
