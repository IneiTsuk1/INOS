/* netstat: the TCP connections and the UDP ports of this machine, one a line
   (from /proc/connections). "Unread" is what arrived and the program has not
   read, "unsent" what the other end has not acknowledged. */
#include "libc.h"

int main(int argc, char **argv) {
    char kind[8], local[64], remote[64], state[16];
    unsigned long unread, unsent;
    if (argc > 1) {
        fprintf(stderr, "Usage: %s\n", argv[0]);
        return 2;
    }
    FILE *in = fopen("/proc/connections", "r");
    if (in == NULL) {
        fprintf(stderr, "netstat: %s\n", strerror(errno));
        return 1;
    }
    printf("%-5s %-28s %-28s %-12s %7s %7s\n", "Kind", "Here", "There", "State", "Unread", "Unsent");
    while (fscanf(in, "%7s %63s %63s %15s %lu %lu", kind, local, remote, state, &unread, &unsent) == 6) {
        printf("%-5s %-28s %-28s %-12s %7lu %7lu\n", kind, local, remote, state, unread, unsent);
    }
    fclose(in);
    return 0;
}
