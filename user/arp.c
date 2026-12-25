/* arp: the machines on our network that this one knows, IPv4 and IPv6 alike
   (from /proc/neighbours). Ping one to have it looked up. */
#include "libc.h"

int main(int argc, char **argv) {
    char address[64], mac[24], state[16];
    unsigned long seconds;
    if (argc > 1) {
        fprintf(stderr, "Usage: %s\n", argv[0]);
        return 2;
    }
    FILE *in = fopen("/proc/neighbours", "r");
    if (in == NULL) {
        fprintf(stderr, "arp: %s\n", strerror(errno));
        return 1;
    }
    printf("%-40s %-18s %-7s %s\n", "Address", "MAC", "State", "Seconds ago");
    while (fscanf(in, "%63s %23s %15s %lu", address, mac, state, &seconds) == 4) {
        printf("%-40s %-18s %-7s %lu\n", address, mac, state, seconds);
    }
    fclose(in);
    return 0;
}
