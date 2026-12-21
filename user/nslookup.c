/* nslookup NAME: look a name up with DNS, from user mode (step 51).
   The kernel's "host" command does the same inside the kernel. */
#include "syscall.h"
#include "net.h"

int main(void) {
    char text[128];
    char *words[2];
    int64_t n = args(text, sizeof(text));
    if (n <= 0 || split_args(text, words, 2) != 1) {
        print_error("usage: nslookup NAME\n");
        return 2;
    }
    uint32_t server, ip;
    if (dns_server(&server)) {
        char s[16];
        print("Server: ");
        print(ip_text(server, s));
        print(" (from /etc/resolv.conf)\n");
    }
    const char *error = resolve(words[0], &ip);
    if (error != 0) {
        print_error("nslookup: ");
        print_error(words[0]);
        print_error(": ");
        print_error(error);
        print_error("\n");
        return 1;
    }
    char a[16];
    print(words[0]);
    print(" has address ");
    print(ip_text(ip, a));
    print("\n");
    return 0;
}
