/* Which devices this machine has, and when that changes (docs/app-api.md). Any
   program may ask, also an app without permissions: it says that there is a
   microphone, and gives nobody the use of it. */
#pragma once
#include <stdbool.h>

struct device {
    char class[12];                 /* display, speaker, microphone, disk, partition, network,
                                       keyboard or mouse; there may be more one day */
    char name[24];                  /* "sda", "net0": no other of its class has it */
    char parent[24];                /* a partition's disk; or "" */
    char state[12];                 /* ready; unplugged: a network card without its cable;
                                       read-only: a disk that cannot be written */
    bool removable;                 /* it may be pulled out */
    char model[48];                 /* what it calls itself, or "" */
};

/* Those of one class, or of all of them (NULL). How many are in `out`, which has
   room for `most`; or -1. */
int devices_list(const char *class, struct device *out, int most);

/* Wait for changes: a descriptor that poll finds readable (POLLIN) once the list
   is another than when it was opened, or than at the last devices_changed.
   Close it at the end.

       int watch = devices_watch();
       for (;;) {
           count = devices_list(NULL, devices, MOST);
           ...
           devices_changed(watch);          waits
       }

   Watch first and list then, as here: so no change is missed. */
int devices_watch(void);
/* Take note of the change; waits for one if there is none yet. 0, or -1. */
int devices_changed(int watch);
