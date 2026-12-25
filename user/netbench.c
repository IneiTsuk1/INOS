/* netbench: how fast TCP is, both ways, and how long a message takes there
   and back.
     netbench [-t SECONDS]           on this machine, over the loopback interface
     netbench -s                     be the other end, for another machine
     netbench [-t SECONDS] HOST      measure the network to that machine */
#include "libc.h"
#include "net.h"

#define PORT 5001

static char buffer[65536];

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static bool read_all(int s, void *data, size_t size) {
    for (size_t got = 0; got < size; ) {
        ssize_t n = read(s, (char *)data + got, size - got);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

/* One client. It says with a letter what it wants: to send, to receive, or
   to have each byte sent back. */
static void serve(int s) {
    char what;
    int on = 1;
    ssize_t n;
    uint64_t total = 0;
    timeout(s, 10000);
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    if (read(s, &what, 1) != 1) return;
    if (what == 's') {
        while ((n = read(s, buffer, sizeof(buffer))) > 0) total += (uint64_t)n;
        write(s, &total, sizeof(total));
    } else if (what == 'r') {
        while (write(s, buffer, sizeof(buffer)) > 0) continue;
    } else if (what == 'e') {
        while ((n = read(s, buffer, sizeof(buffer))) > 0) if (write(s, buffer, (size_t)n) != n) break;
    }
}

static int start_server(void) {
    int s = socket(SOCKET_TCP);
    if (s >= 0 && bind(s, PORT) == 0 && listen(s) == 0) return s;
    fprintf(stderr, "netbench: port %d: %s\n", PORT, strerror(errno));
    return -1;
}

static void serve_all(int server) {
    for (;;) {
        int s = accept(server, NULL);
        if (s < 0) {
            usleep(10 * 1000);
            continue;
        }
        serve(s);
        close(s);
    }
}

static int dial(const struct net_address *to, char what) {
    int on = 1, s = socket(SOCKET_TCP);
    if (s < 0) return -1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    timeout(s, 10000);
    if (connect(s, to) == 0 && write(s, &what, 1) == 1) return s;
    fprintf(stderr, "netbench: %s\n", strerror(errno));
    close(s);
    return -1;
}

static void show_rate(const char *what, uint64_t total, uint64_t us) {
    printf("%s: %.1f MiB/s (%.0f Mbit/s)\n", what, (double)total / 1048576 * 1e6 / (double)us, (double)total * 8 / (double)us);
}

static bool measure_send(const struct net_address *to, uint64_t us) {
    uint64_t sent = 1, arrived = 0, start = now_us();
    int s = dial(to, 's');
    if (s < 0) return false;
    while (now_us() - start < us) {
        ssize_t n = write(s, buffer, sizeof(buffer));
        if (n <= 0) break;
        sent += (uint64_t)n;
    }
    shutdown(s, SHUT_WR);
    bool ok = read_all(s, &arrived, sizeof(arrived)) && arrived == sent - 1;
    show_rate("send   ", arrived, now_us() - start);
    close(s);
    return ok;
}

static bool measure_receive(const struct net_address *to, uint64_t us) {
    uint64_t total = 0, start = now_us();
    ssize_t n = 1;
    int s = dial(to, 'r');
    if (s < 0) return false;
    while (now_us() - start < us && (n = read(s, buffer, sizeof(buffer))) > 0) total += (uint64_t)n;
    show_rate("receive", total, now_us() - start);
    close(s);
    return n > 0;
}

static bool measure_echo(const struct net_address *to, uint64_t us) {
    uint64_t rounds = 0, start = now_us();
    char byte = 'x';
    int s = dial(to, 'e');
    if (s < 0) return false;
    while (now_us() - start < us) {
        if (write(s, &byte, 1) != 1 || !read_all(s, &byte, 1)) break;
        rounds++;
    }
    uint64_t took = now_us() - start;
    close(s);
    if (rounds == 0) return false;
    printf("a byte there and back: %.1f us, %.0f times a second\n", (double)took / (double)rounds,
           (double)rounds * 1e6 / (double)took);
    return true;
}

int main(int argc, char **argv) {
    uint64_t seconds = 3;
    bool be_server = false, ok = true;
    int option, child = -1;
    while ((option = getopt(argc, argv, "st:")) != -1) {
        if (option == 's') be_server = true;
        else if (option == 't') ok = ok && parse_number(optarg, &seconds) && seconds >= 1 && seconds <= 3600;
        else ok = false;
    }
    if (!ok || argc - optind > (be_server ? 0 : 1)) {
        fprintf(stderr, "Usage: netbench [-t SECONDS] [HOST]\n       netbench -s\n");
        return 2;
    }
    struct net_address to;
    const char *host = optind < argc ? argv[optind] : "127.0.0.1", *error = resolve_address(host, &to);
    if (error) {
        fprintf(stderr, "netbench: %s: %s\n", host, error);
        return 1;
    }
    to.port = PORT;
    if (be_server || optind == argc) {
        int server = start_server();
        if (server < 0) return 1;
        if (be_server) {
            printf("netbench: waiting on port %d\n", PORT);
            fflush(stdout);
        } else {
            child = fork();
        }
        if (be_server || child == 0) serve_all(server);
        close(server);
        if (child < 0) {
            fprintf(stderr, "netbench: %s\n", strerror(errno));
            return 1;
        }
    }
    uint64_t us = seconds * 1000000;
    ok = measure_send(&to, us) && measure_receive(&to, us) && measure_echo(&to, us);
    if (child > 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }
    if (!ok) fprintf(stderr, "netbench: a connection ended too soon\n");
    return ok ? 0 : 1;
}
