/* How this machine is connected (docs/app-api.md). Any program may ask; to talk
   to others is another matter (sockets, inos.h and net.h). To hear when the
   cable goes: devices_watch (device.h). */
#pragma once
#include <stdbool.h>

struct network_state {
    bool there, linked;                 /* a network card; its cable */
    char address[16], netmask[16], router[16], dns[16];     /* IPv4, or "" */
    char mac[18];
    unsigned lease;                     /* seconds; 0: not from DHCP */
    unsigned long sent, received;       /* frames */
};
void network_look(struct network_state *out);
