#include "shell.h"
#include "net.h"
#include "e1000e.h"
#include "print.h"
#include "ip.h"
#include "thread.h"
#include "string.h"
#include "keyboard.h"
#include "udp.h"
#include "dhcp.h"
#include "dns.h"
#include "tcp.h"
#include "ipv6.h"
#include "loopback.h"
#include "neighbour.h"
#include "packet.h"
#include "inos/errno.h"
#include "heap.h"
#include "timer.h"

/* Commands for the network (steps 46 to 49). */

/* What the card and the packets are doing. */
static void show_card(void) {
    struct e1000e_stats card;
    uint64_t sent, received, dropped, total, unused, failed, looped, lost, overtook;
    e1000e_counts(&sent, &received, &dropped);
    e1000e_stats(&card);
    packet_counts(&total, &unused, &failed);
    loopback_counts(&looped, &lost, &overtook);
    kprintf("      %lu frames sent, %lu received, %lu dropped\n", sent, received, dropped);
    kprintf("      %lu checksums left to the card, %lu frames waited for room\n", card.checksums, card.waited);
    for (int i = 0; i < E1000E_RX_QUEUES; i++) {
        kprintf("      receive queue %d: %lu frames in %lu interrupts\n", i, card.queue_frames[i],
                card.queue_interrupts[i]);
    }
    kprintf("      %lu pings answered, %lu UDP echoes\n", icmp_answered(), udp_echoed());
    kprintf("lo    %lu packets, %lu lost, %lu out of order\n", looped, lost, overtook);
    kprintf("      %lu packet buffers, %lu free, %lu times none left\n", total, unused, failed);
}

/* ifconfig: our addresses, and how many frames went each way.
   ifconfig IP [NETMASK [GATEWAY [DNS]]]: use this address (step 47); what is
   left out stays as it is. ifconfig dhcp: ask for one again. */
static void cmd_ifconfig(int argc, char **argv) {
    if (!e1000e_present()) {
        shell_error("ifconfig: no network card\n");
        return;
    }
    if (argc == 2 && strcmp(argv[1], "dhcp") == 0) {
        if (!dhcp_configure()) shell_error("ifconfig: no DHCP server gave an address\n");
        else dns_save_config();
    } else if (argc > 5) {
        shell_usage(argv[0]);
        return;
    } else if (argc > 1) {
        struct net_config next = net;
        ip_addr *fields[] = { &next.address, &next.netmask, &next.gateway, &next.dns };
        next.fixed = true;
        next.lease_seconds = 0;
        for (int i = 1; i < argc; i++) {
            if (!ip_parse(argv[i], fields[i - 1])) {
                shell_usage(argv[0]);
                return;
            }
        }
        /* The router of the network that we were on is of no use on another. */
        if (argc < 4 && !net_config_ok(&next)) next.gateway = 0;
        if (!net_config_ok(&next)) {
            shell_error("ifconfig: that address, netmask and gateway do not fit together\n");
            return;
        }
        dhcp_use_fixed(&next);
        dns_save_config();
    }
    char a[INET_TEXT], b[INET_TEXT], c[16], m[18];
    struct ipv6_config v6;
    ipv6_get_config(&v6);
    kprintf("eth0  MAC %s\n", mac_text(net.mac, m));
    kprintf("      IP %s  netmask %s  gateway %s\n", ip_text(net.address, a),
            ip_text(net.netmask, b), ip_text(net.gateway, c));
    kprintf("      DNS %s  ", ip_text(net.dns, a));
    if (net.lease_seconds != 0) {
        kprintf("lease %u s (from DHCP), %u s left\n", net.lease_seconds, dhcp_seconds_left());
    } else {
        kprintf("(not from DHCP)\n");
    }
    if (!addr_is_zero(v6.link_local)) kprintf("      IPv6 %s (this network only)\n", addr_text(v6.link_local, a));
    if (!addr_is_zero(v6.address)) kprintf("      IPv6 %s/%d\n", addr_text(v6.address, a), v6.prefix_length);
    if (!addr_is_zero(v6.gateway)) kprintf("      IPv6 gateway %s\n", addr_text(v6.gateway, a));
    if (!addr_is_zero(v6.dns)) kprintf("      IPv6 DNS %s\n", addr_text(v6.dns, a));
    show_card();
}

/* arp [IP]: show the table of neighbours (IPv4 and IPv6), or find one
   address's MAC. arp -d IP: forget it (step 47). */
static void cmd_arp(int argc, char **argv) {
    struct net_addr ip;
    if (argc == 1) {
        neighbour_list();
        return;
    }
    if (argc == 3 && strcmp(argv[1], "-d") == 0 && addr_parse(argv[2], &ip)) {
        neighbour_forget(ip);
        return;
    }
    if (argc != 2 || !addr_parse(argv[1], &ip)) {
        shell_usage(argv[0]);
        return;
    }
    uint8_t mac[6];
    char m[18];
    if (e1000e_present() && neighbour_resolve(ip, mac, 2000)) {
        kprintf("%s is at %s\n", argv[1], mac_text(mac, m));
    } else {
        shell_error("arp: no answer from %s\n", argv[1]);
    }
}

static bool parse_count(const char *text, uint32_t *out) {
    if (*text < '0' || *text > '9') return false;
    uint32_t value = 0;
    while (*text >= '0' && *text <= '9') value = value * 10 + (*text++ - '0');
    *out = value;
    return *text == '\0';
}

/* An address, or a name to look up with DNS (step 48). */
static bool find_address(const char *command, const char *text, struct net_addr *out) {
    if (addr_parse(text, out)) return true;
    if (dns_lookup(text, out)) return true;
    shell_error("%s: %s: %s\n", command, text, dns_error());
    return false;
}

/* ping HOST [COUNT]: send echo requests, one a second (step 47). HOST can
   be a name since step 48. */
static void cmd_ping(int argc, char **argv) {
    struct net_addr to;
    uint32_t count = 4;
    if (argc < 2 || argc > 3 || (argc == 3 && (!parse_count(argv[2], &count) || count == 0))) {
        shell_usage(argv[0]);
        return;
    }
    if (!find_address(argv[0], argv[1], &to)) return;
    char address[INET_TEXT];
    addr_text(to, address);
    keyboard_interrupted();                      /* forget an old Ctrl+C */
    kprintf("PING %s (%s): %d bytes of data\n", argv[1], address, 32);
    uint32_t sent = 0, received = 0;
    for (uint32_t i = 1; i <= count && !keyboard_interrupted(); i++) {
        uint8_t ttl = 0;
        sent++;
        int64_t us = icmp_ping(to, 1000, &ttl);
        if (us >= 0) {
            kprintf("reply from %s: seq=%u ttl=%u time=%lu.%03lu ms\n", address, i, ttl,
                    (uint64_t)us / 1000, (uint64_t)us % 1000);
            received++;
            if (i < count) thread_sleep(1000);
        } else {
            kprintf("no reply from %s: seq=%u\n", address, i);
        }
    }
    kprintf("%u sent, %u received\n", sent, received);
}

/* host NAME: look a name up with DNS (step 48). */
static void cmd_host(int argc, char **argv) {
    struct net_addr address;
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    if (!find_address(argv[0], argv[1], &address)) return;
    char a[INET_TEXT];
    kprintf("%s has address %s\n", argv[1], addr_text(address, a));
}

/* dhcp: ask for an address again (step 48). dhcp renew: ask to keep the
   one we have, as the kernel does by itself in time. */
static void cmd_dhcp(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "renew") == 0) {
        if (!dhcp_renew()) shell_error("dhcp: not renewed\n");
        return;
    }
    if (argc != 1) {
        shell_usage("dhcp");
        return;
    }
    if (!e1000e_present() || !dhcp_configure()) shell_error("dhcp: failed\n");
    else dns_save_config();                       /* user programs read it (step 51) */
}

/* udpsend HOST PORT WORDS...: send the words as one datagram (step 48). */
static void cmd_udpsend(int argc, char **argv) {
    struct net_addr to;
    uint32_t port;
    if (argc < 4 || !parse_count(argv[2], &port) || port == 0 || port > 65535) {
        shell_usage(argv[0]);
        return;
    }
    if (!find_address(argv[0], argv[1], &to)) return;
    char text[513];
    size_t length = 0;
    for (int i = 3; i < argc; i++) {
        size_t word = strlen(argv[i]);
        if (length + word + 1 > 512) break;           /* plenty for typing */
        memcpy(text + length, argv[i], word);
        length += word;
        text[length++] = i + 1 < argc ? ' ' : '\n';
    }
    /* Any free port above 1023 will do as ours; the other side answers to it. */
    struct packet *p = udp_packet(text, length);
    if (p == NULL || !udp_send(to, 40000, (uint16_t)port, p)) {
        shell_error("udpsend: could not reach %s\n", argv[1]);
        return;
    }
    kprintf("sent %lu bytes to %s port %u\n", length, argv[1], port);
}

/* The UDP ports that something listens on. */
static void list_udp(void) {
    uint16_t ports[64];
    int count = udp_ports(ports, 64);
    for (int i = 0; i < count; i++) kprintf("udp *:%u *:* - 0 0\n", ports[i]);
}

void net_list_connections(bool details) {
    tcp_list(details);
    list_udp();
}

/* netstat: every TCP connection and the state it is in (step 49), with how
   many bytes wait to be read and to be acknowledged, and the UDP ports. */
static void cmd_netstat(int argc, char **argv) {
    (void)argv;
    if (argc != 1) {
        shell_usage("netstat");
        return;
    }
    net_list_connections(true);
}

/* badline [LOSE [REORDER]]: make the loopback interface lose or reorder
   so many of every 100 packets, to test TCP (item 55). */
static void cmd_badline(int argc, char **argv) {
    uint32_t lose = 0, reorder = 0;
    if (argc > 3 || (argc > 1 && !parse_count(argv[1], &lose)) || (argc > 2 && !parse_count(argv[2], &reorder)) ||
        lose > 90 || reorder > 90) {
        shell_usage(argv[0]);
        return;
    }
    loopback_set_faults(lose, reorder);
    kprintf("lo: loses %u%% of its packets, and %u%% overtake others\n", lose, reorder);
}

/* fetch HOST PORT PATH [FILE]: get a web page with HTTP, over our own
   tcp_connect (step 50). Prints it, or saves its body in FILE. */
static void cmd_fetch(int argc, char **argv) {
    struct net_addr to;
    uint32_t port;
    if (argc < 4 || argc > 5 || !parse_count(argv[2], &port) || port == 0 || port > 65535 ||
        argv[3][0] != '/') {
        shell_usage(argv[0]);
        return;
    }
    if (!find_address(argv[0], argv[1], &to)) return;
    uint64_t start = timer_ticks();
    struct tcp_connection *c = tcp_connect(to, (uint16_t)port, 3000);
    if (c == NULL) {
        shell_error("fetch: could not connect to %s port %u\n", argv[1], port);
        return;
    }
    struct captured request = { 0 };
    print_capture_start(&request, NULL);
    kprintf("GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: myos\r\n\r\n", argv[3], argv[1]);
    print_capture_stop();
    bool sent = request.data != NULL && tcp_write(c, request.data, request.length, false, false) == (int64_t)request.length;
    kfree(request.data);
    /* Read until they close the connection (HTTP/1.0 marks the end that
       way), growing the buffer as needed, up to 8 MiB. */
    size_t size = 16384, length = 0;
    char *answer = sent ? kmalloc(size + 1) : NULL;
    bool complete = false;
    while (answer != NULL) {
        if (length == size) {
            char *bigger = size < 8 * 1024 * 1024 ? kmalloc(2 * size + 1) : NULL;
            if (bigger == NULL) break;
            memcpy(bigger, answer, length);
            kfree(answer);
            answer = bigger;
            size *= 2;
        }
        int64_t n = tcp_read(c, answer + length, size - length, false, 5000);
        if (n <= 0) {
            complete = n == 0;
            break;
        }
        length += (size_t)n;
    }
    tcp_close(c);
    uint64_t ticks = timer_ticks() - start;
    if (answer == NULL || !complete) {
        shell_error("fetch: the answer did not arrive in full\n");
        kfree(answer);
        return;
    }
    answer[length] = '\0';
    /* The headers end with an empty line. */
    char *body = answer;
    while (*body != '\0' && strncmp(body, "\r\n\r\n", 4) != 0) body++;
    if (*body == '\0') {
        shell_error("fetch: that was not an HTTP answer\n");
        kfree(answer);
        return;
    }
    *body = '\0';
    body += 4;
    size_t body_length = length - (size_t)(body - answer);
    char *line_end = answer;
    while (*line_end != '\0' && *line_end != '\r') line_end++;
    *line_end = '\0';
    if (argc == 5) {
        if (shell_write_file(argv[4], body, body_length, false)) {
            uint64_t ms = ticks * 10 > 0 ? ticks * 10 : 10;
            kprintf("%s: saved %lu bytes to %s in %lu ms (%lu KiB/s)\n", answer, body_length,
                    argv[4], ms, body_length * 1000 / 1024 / ms);
        }
    } else {
        kprintf("%s\n", answer);                   /* the status line */
        for (size_t i = 0; i < body_length; i++) kprintf("%c", body[i]);
    }
    kfree(answer);
}

const struct command net_commands[] = {
    { "ifconfig", "ifconfig [dhcp | IP [NETMASK [GATEWAY [DNS]]]]", "show the network card, or set our address", NEEDS_NOTHING, cmd_ifconfig },
    { "arp",    "arp [-d] [IP]",     "show who is on our network, look up or forget an address", NEEDS_NOTHING, cmd_arp },
    { "ping",   "ping HOST [COUNT]", "send echo requests and time the replies",  NEEDS_NOTHING, cmd_ping },
    { "host",   "host NAME",         "look a name up with DNS",                  NEEDS_NOTHING, cmd_host },
    { "dhcp",   "dhcp [renew]",      "ask the network for an address again",     NEEDS_NOTHING, cmd_dhcp },
    { "udpsend", "udpsend HOST PORT WORDS...", "send the words in one UDP datagram", NEEDS_NOTHING, cmd_udpsend },
    { "netstat", "netstat",          "list TCP connections and UDP ports",       NEEDS_NOTHING, cmd_netstat },
    { "badline", "badline [LOSE [REORDER]]", "lose or reorder so many % of the loopback packets", NEEDS_NOTHING, cmd_badline },
    { "fetch",  "fetch HOST PORT PATH [FILE]", "get a web page, or save it in FILE", NEEDS_NOTHING, cmd_fetch },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
