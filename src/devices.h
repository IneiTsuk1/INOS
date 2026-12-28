#pragma once
#include <stdbool.h>
#include <stdint.h>

/* What this machine has, for programs: one list of the screen, sound, network
   cards, disks, keyboards and mice, whatever driver each has (/proc/devices),
   and a way to wait until it changes (device_watch, sys_device.c). The drivers
   are not here: this asks them. */

/* Print the list, a device a line:
     CLASS NAME PARENT STATE fixed|removable MODEL
   CLASS   display, speaker, microphone, disk, partition, network, keyboard, mouse
   NAME    without spaces, and no other device of its class has it
   PARENT  a partition's disk; else -
   STATE   ready; unplugged: a network card without its cable; read-only: a disk
           that can only be read, also because it failed too often
   MODEL   the rest of the line: what it calls itself, or - */
void devices_show(void);

/* Start the thread that watches the network cable, which tells nobody. */
void devices_init(void);

/* Something in that list is different now. Never sleeps, and may be called from
   interrupts. */
void devices_changed(void);

/* How often that was. Wait until it is not `seen` any more: 0, -EAGAIN, or
   -EINTR. */
uint64_t devices_generation(void);
int64_t devices_wait(uint64_t seen, bool nonblock);

/* For devices_show, from the drivers: print a line for each of theirs. */
void device_line(const char *class, const char *name, const char *parent, const char *state, bool removable,
                 const char *model);
