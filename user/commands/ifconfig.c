/* ifconfig: show how this machine is on the network.
   ifconfig [-s] IP NETMASK [GATEWAY [DNS]]: use this IPv4 address from now on.
   ifconfig [-s] dhcp: ask the network for one instead.
   -s: save it in /etc/network too, for the next start. Root only. */
#include "libc.h"
#include "net.h"

#define SETTINGS "/etc/network"

static int usage(void) {
    fprintf(stderr, "Usage: ifconfig\n       ifconfig [-s] IP NETMASK [GATEWAY [DNS]]\n       ifconfig [-s] dhcp\n");
    return 2;
}

static bool show(const char *path) {
    char line[128];
    FILE *in = fopen(path, "r");
    if (in == NULL) return false;
    while (fgets(line, sizeof(line), in)) fputs(line, stdout);
    fclose(in);
    return true;
}

/* Write the settings to a new file and rename it, so that a half written one
   is never read. */
static bool save(int count, char **words) {
    FILE *out = fopen(SETTINGS ".new", "w");
    if (out == NULL) return false;
    fprintf(out, "# How this machine gets its IPv4 address: \"dhcp\", or\n"
                 "# \"static ADDRESS NETMASK [GATEWAY [DNS]]\". Written by ifconfig -s.\n");
    if (strcmp(words[0], "dhcp") != 0) fprintf(out, "static ");
    for (int i = 0; i < count; i++) fprintf(out, "%s%s", words[i], i + 1 < count ? " " : "\n");
    bool ok = !ferror(out);
    if (fclose(out) != 0) ok = false;
    if (ok && rename(SETTINGS ".new", SETTINGS) == 0) return true;
    int why = errno;
    unlink(SETTINGS ".new");
    errno = why;
    return false;
}

int main(int argc, char **argv) {
    struct net_setup setup = { 0 };
    uint32_t *fields[] = { &setup.address, &setup.netmask, &setup.gateway, &setup.dns };
    if (argc == 1) {
        if (show("/proc/netcard") && show("/proc/net")) return 0;
        fprintf(stderr, "ifconfig: %s\n", strerror(errno));
        return 1;
    }
    bool keep = strcmp(argv[1], "-s") == 0;
    int first = keep ? 2 : 1, count = argc - first;
    if (count == 1 && strcmp(argv[first], "dhcp") == 0) {
        setup.use_dhcp = 1;
    } else {
        if (count < 2 || count > 4) return usage();
        for (int i = 0; i < count; i++) if (!parse_ip(argv[first + i], fields[i])) return usage();
    }
    if (net_configure(&setup) < 0) {
        fprintf(stderr, "ifconfig: %s\n",
                errno == EINVAL ? "that address, netmask and gateway do not fit together" :
                errno == ETIMEDOUT ? "no DHCP server gave an address" :
                errno == ENODEV ? "there is no network card" :
                errno == EPERM ? "only root can do this" : strerror(errno));
        return 1;
    }
    if (keep && !save(count, argv + first)) {
        fprintf(stderr, "ifconfig: it is in use, but not saved: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}
