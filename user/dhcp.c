/* dhcp: ask the network for an address again. Root only. */
#include "libc.h"

int main(void) {
    if (net_renew() == 0) return 0;
    fprintf(stderr, "dhcp: %s\n", errno == ETIMEDOUT ? "no server gave an address" :
                                  errno == ENODEV ? "there is no network card" :
                                  errno == EPERM ? "only root can do this" : strerror(errno));
    return 1;
}
