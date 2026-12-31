#pragma once
#include "inos/abi.h"           /* struct pollfd, nfds_t, POLLIN ... */

/* Wait until one of the `count` descriptors is ready, for at most
   `timeout` ms (0: just look, -1: no limit). Returns how many have
   revents set, 0 if the time ran out, or -1 with errno set (EINTR
   after a signal). At most 64 descriptors. */
int poll(struct pollfd *fds, nfds_t count, int timeout);
