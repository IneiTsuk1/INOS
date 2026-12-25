/* ping HOST [COUNT]: ask a machine to answer, once a second, and say how long
   each answer took. 4 times if COUNT is not given. Ctrl+C stops it. */
#include "libc.h"
#include "net.h"

int main(int argc, char **argv) {
    uint64_t count = 4;
    struct net_address to;
    uint32_t ttl;
    char address[INET_TEXT];
    if (argc < 2 || argc > 3 || (argc == 3 && (!parse_number(argv[2], &count) || count == 0))) {
        fprintf(stderr, "Usage: ping HOST [COUNT]\n");
        return 2;
    }
    const char *error = resolve_address(argv[1], &to);
    if (error) {
        fprintf(stderr, "ping: %s: %s\n", argv[1], error);
        return 1;
    }
    address_text(&to, address);
    uint64_t received = 0;
    for (uint64_t i = 1; i <= count; i++) {
        int64_t us = ping_address(&to, 1000, &ttl);
        if (us >= 0) {
            printf("reply from %s: seq=%lu ttl=%u time=%.3f ms\n", address, i, ttl, (double)us / 1000);
            received++;
            if (i < count) sleep(1);
        } else if (errno == ETIMEDOUT) {
            printf("no reply from %s: seq=%lu\n", address, i);
        } else {
            fprintf(stderr, "ping: %s\n", errno == ENODEV ? "there is no network card" :
                                          errno == ENOTCONN ? "this machine has no address" : strerror(errno));
            return 1;
        }
    }
    printf("%lu sent, %lu received\n", count, received);
    return received ? 0 : 1;
}
