/* nslookup NAME: look a name up with DNS, from user mode (step 51).
   The kernel's "host" command does the same inside the kernel. */
#include "libc.h"
#include "net.h"

int main(void) {
    char text[128];
    char *words[2];
    int64_t n = args(text, sizeof(text));
    if (n <= 0 || split_args(text, words, 2) != 1) {
        print_error("usage: nslookup NAME\n");
        return 2;
    }
    struct net_address server, ip;
    char a[INET_TEXT];
    if (dns_server(&server)) {
        print("Server: ");
        print(address_text(&server, a));
        print(" (from /etc/resolv.conf)\n");
    }
    const char *error = resolve_address(words[0], &ip);
    if (error != 0) {
        print_error("nslookup: ");
        print_error(words[0]);
        print_error(": ");
        print_error(error);
        print_error("\n");
        return 1;
    }
    print(words[0]);
    print(" has address ");
    print(address_text(&ip, a));
    print("\n");
    return 0;
}
