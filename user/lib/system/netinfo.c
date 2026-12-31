/* See netinfo.h. */
#include "netinfo.h"
#include "libc.h"

void network_look(struct network_state *out) {
    char line[80];
    memset(out, 0, sizeof(*out));
    FILE *f = fopen("/proc/netcard", "re");
    while (f && fgets(line, sizeof(line), f)) {
        char word[8];
        if (sscanf(line, "MAC: %17s", out->mac) == 1) out->there = true;
        if (sscanf(line, "Link: %7s", word) == 1) out->linked = strcmp(word, "up") == 0;
        sscanf(line, "Lease: %u", &out->lease);
        sscanf(line, "Sent: %lu", &out->sent);
        sscanf(line, "Received: %lu", &out->received);
    }
    if (f) fclose(f);
    f = fopen("/proc/net", "re");
    while (f && fgets(line, sizeof(line), f)) {
        sscanf(line, "Address: %15s", out->address);
        sscanf(line, "Netmask: %15s", out->netmask);
        sscanf(line, "Gateway: %15s", out->router);
        sscanf(line, "DNS: %15s", out->dns);
    }
    if (f) fclose(f);
}
