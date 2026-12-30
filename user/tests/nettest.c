/* nettest: do the network calls do what docs/network.md says? Everything goes
   over the loopback interface, so it needs no network. Part of `make test`.
     nettest              all of it
     nettest bulk [MIB]   only a transfer whose every byte is checked: for a
                          line that loses packets (the shell's "badline") */
#include "libc.h"
#include "net.h"

#define PORT 7100

static int failures, checks;

static void check(bool ok, const char *what) {
    int why = errno;
    checks++;
    if (ok) return;
    failures++;
    printf("nettest: FAILED: %s (errno %d: %s)\n", what, why, strerror(why));
}

/* Did a call fail as it should? */
static void check_error(int64_t result, int wanted, const char *what) {
    check(result == -1 && errno == wanted, what);
}

static struct net_address at(const char *address, uint16_t port) {
    struct net_address a;
    if (!parse_address(address, &a)) check(false, address);
    a.port = port;
    return a;
}

static int listen_on(uint16_t port) {
    int s = socket(SOCKET_TCP);
    check(s >= 0 && bind(s, port) == 0 && listen(s) == 0, "listen");
    return s;
}

static int poll_one(int fd, int events, int ms) {
    struct pollfd p = { .fd = fd, .events = (short)events };
    int n = poll(&p, 1, ms);
    return n <= 0 ? n : p.revents;
}

static int option_of(int s, int level, int option) {
    int value = -1;
    uint32_t size = sizeof(value);
    check(getsockopt(s, level, option, &value, &size) == 0 && size == sizeof(value), "getsockopt");
    return value;
}

static bool set_nonblock(int fd) { return fcntl(fd, F_SETFL, O_NONBLOCK) == 0; }

/* ---- Addresses as text ----------------------------------------------------------------- */

static void test_text(void) {
    static const struct { const char *in, *out; } good[] = {
        { "10.0.2.15", "10.0.2.15" }, { "255.255.255.255", "255.255.255.255" }, { "::", "::" }, { "::1", "::1" },
        { "FE80:0:0:0:5054:ff:fe12:3456", "fe80::5054:ff:fe12:3456" }, { "1::", "1::" }, { "2001:db8::1:0:0:1", "2001:db8::1:0:0:1" },
        { "1:0:2:3:4:5:6:7", "1:0:2:3:4:5:6:7" }, { "::ffff:1.2.3.4", "1.2.3.4" }, { "1:2:3:4:5:6:7:8", "1:2:3:4:5:6:7:8" },
    };
    static const char *const bad[] = { "", "1.2.3", "1.2.3.4.5", "256.1.1.1", ":", ":::", "1:2", "1::2::3", "12345::",
                                       "1:2:3:4:5:6:7:8:9", "1:2:3:4:5:6:7:", "::1x", "g::", "1:2:3:4:5:6:7::8", "1.2.3.4x" };
    char text[INET_TEXT];
    uint8_t a[16];
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        check(inet_from_text(good[i].in, a) && strcmp(inet_to_text(a, text), good[i].out) == 0, good[i].in);
    }
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) check(!inet_from_text(bad[i], a), bad[i]);
}

/* ---- TCP --------------------------------------------------------------------------------- */

/* Open a connection to our own `server`, without ever waiting in a call. */
static void open_pair(int server, const struct net_address *to, int *client, int *accepted) {
    struct net_address from, ours, theirs;
    int s = socket(SOCKET_TCP);
    check(set_nonblock(s), "O_NONBLOCK on a socket");
    check_error(read(s, &from, 1), ENOTCONN, "read before connect");
    int n = connect(s, to);
    check(n == 0 || errno == EINPROGRESS, "connect says EINPROGRESS");
    check(poll_one(s, POLLOUT, 2000) == POLLOUT, "POLLOUT when connected");
    check(option_of(s, SOL_SOCKET, SO_ERROR) == 0, "SO_ERROR is 0 when connected");
    check_error(connect(s, to), EISCONN, "a second connect");
    check(poll_one(server, POLLIN, 2000) == POLLIN, "POLLIN when a connection waits");
    int c = accept(server, &from);
    check(c >= 0, "accept");
    check(getsockname(s, &ours) == 0 && same_address(&ours, &from), "getsockname is what accept says");
    check(getpeername(s, &theirs) == 0 && same_address(&theirs, to), "getpeername is what we connected to");
    *client = s;
    *accepted = c;
}

static void test_tcp(const char *address) {
    struct net_address to = at(address, PORT);
    char text[32];
    int s, c, server = listen_on(PORT), second = socket(SOCKET_TCP);
    check(bind(second, PORT) == 0 && listen(second) == -1 && errno == EADDRINUSE, "two programs on one port");
    close(second);
    set_nonblock(server);
    check_error(accept(server, NULL), EAGAIN, "accept with nobody there");
    check(poll_one(server, POLLIN, 0) == 0, "poll with nobody there");
    open_pair(server, &to, &s, &c);
    check_error(read(s, text, 1), EAGAIN, "read with nothing there");
    check(write(c, "hello", 5) == 5 && poll_one(s, POLLIN, 2000) == POLLIN, "POLLIN when data waits");
    check(read(s, text, sizeof(text)) == 5 && memcmp(text, "hello", 5) == 0, "the data");

    /* A reader that waits must wake at once, not at its time limit. */
    timeout(c, 5000);
    uint64_t start = uptime();
    int child = fork();
    if (child == 0) {
        usleep(50 * 1000);
        _exit(write(s, "late", 4) == 4 ? 0 : 1);
    }
    check(read(c, text, sizeof(text)) == 4 && uptime() - start < 1000, "a waiting read wakes for data");
    waitpid(child, NULL, 0);
    timeout(c, 100);
    start = uptime();
    check_error(read(c, text, sizeof(text)), ETIMEDOUT, "a read with a time limit");
    check(uptime() - start >= 90 && uptime() - start < 1000, "the time limit is kept");

    /* Fill the way there: a write must stop, and go on when somebody reads. */
    static char block[65536];
    size_t filled = 0, drained = 0;
    ssize_t n;
    while ((n = write(s, block, sizeof(block))) > 0) filled += (size_t)n;
    check(n == -1 && errno == EAGAIN && filled > 100000, "a write stops when the other end does not read");
    check(poll_one(s, POLLOUT, 0) == 0, "no POLLOUT when full");
    while (drained < filled && (n = read(c, block, sizeof(block))) > 0) drained += (size_t)n;
    check(drained == filled, "all that was written arrives");
    check(poll_one(s, POLLOUT, 2000) == POLLOUT, "POLLOUT when there is room again");

    /* Half closed: the end arrives, and the other way still works. */
    check(write(s, "bye", 3) == 3 && shutdown(s, SHUT_WR) == 0, "shutdown");
    check_error(write(s, "x", 1), EPIPE, "a write after shutdown");
    check(read(c, text, sizeof(text)) == 3 && read(c, text, sizeof(text)) == 0, "the end arrives after the data");
    check(poll_one(c, POLLIN, 0) == POLLIN, "POLLIN at the end");
    check(write(c, "still", 5) == 5 && poll_one(s, POLLIN, 2000) == POLLIN && read(s, text, sizeof(text)) == 5,
          "the other way still works");
    close(c);
    check(poll_one(s, POLLIN, 2000) == POLLIN && read(s, text, sizeof(text)) == 0, "both ends closed");
    close(s);

    /* Closed with data unread: the other end hears that it was lost. */
    open_pair(server, &to, &s, &c);
    check(write(s, "lost", 4) == 4 && poll_one(c, POLLIN, 2000) == POLLIN, "data for a close");
    close(c);
    check(poll_one(s, POLLIN, 2000) & POLLERR, "POLLERR after a reset");
    check(option_of(s, SOL_SOCKET, SO_ERROR) == ECONNRESET, "SO_ERROR after a reset");
    close(s);
    close(server);

    /* Nobody listens: blocking, and not. */
    s = socket(SOCKET_TCP);
    check_error(connect(s, &to), ECONNREFUSED, "connect where nobody listens");
    close(s);
    s = socket(SOCKET_TCP);
    set_nonblock(s);
    check(connect(s, &to) == -1 && (errno == EINPROGRESS || errno == ECONNREFUSED), "the same, non-blocking");
    if (errno == EINPROGRESS) {
        check(poll_one(s, POLLOUT, 2000) & POLLERR, "POLLERR when refused");
        check(option_of(s, SOL_SOCKET, SO_ERROR) == ECONNREFUSED, "SO_ERROR when refused");
    }
    close(s);
    server = listen_on(PORT);                   /* the port is free at once */
    close(server);
}

/* Many connections at once, more than one program's worth of old limits. */
static void test_many(void) {
    enum { MANY = 25 };
    int clients[MANY], accepted[MANY], server = listen_on(PORT);
    struct net_address to = at("127.0.0.1", PORT), from;
    char c;
    for (int i = 0; i < MANY; i++) {
        clients[i] = socket(SOCKET_TCP);
        check(connect(clients[i], &to) == 0, "connect before anyone accepts");
        c = (char)i;
        check(write(clients[i], &c, 1) == 1, "write before anyone accepts");
    }
    for (int i = 0; i < MANY; i++) {
        accepted[i] = accept(server, &from);
        check(accepted[i] >= 0 && read(accepted[i], &c, 1) == 1 && c == (char)i, "accepted in order");
    }
    for (int i = 0; i < MANY; i++) {
        close(clients[i]);
        close(accepted[i]);
    }
    close(server);
}

/* The byte at place `i`: no two neighbouring segments are the same. */
static char pattern(uint64_t i) { return (char)(i * 31 + (i >> 9) * 7 + (i >> 16)); }

static void test_bulk(const char *address, uint64_t size) {
    static char data[50000];
    struct net_address to = at(address, PORT);
    int server = listen_on(PORT), child = fork();
    if (child == 0) {
        int s = socket(SOCKET_TCP);
        if (connect(s, &to) < 0) _exit(1);
        for (uint64_t sent = 0; sent < size; ) {
            size_t n = size - sent < sizeof(data) ? (size_t)(size - sent) : sizeof(data);
            for (size_t i = 0; i < n; i++) data[i] = pattern(sent + i);
            if (write(s, data, n) != (ssize_t)n) _exit(2);
            sent += n;
        }
        _exit(0);
    }
    timeout(server, 10000);
    int c = accept(server, NULL), code = -1;
    uint64_t got = 0, wrong = 0, start = uptime();
    ssize_t n = 0;
    if (c >= 0) {
        timeout(c, 20000);
        while ((n = read(c, data, sizeof(data))) > 0) {
            for (ssize_t i = 0; i < n; i++) wrong += data[i] != pattern(got + (uint64_t)i);
            got += (uint64_t)n;
        }
    }
    check(c >= 0 && n == 0 && got == size, "every byte arrives");
    check(wrong == 0, "every byte is right");
    uint64_t ms = uptime() - start;
    printf("nettest: %lu KiB over %s in %lu ms\n", got / 1024, address, ms);
    close(c);
    close(server);
    check(wait_code(child, &code) == child && code == 0, "the sender");
}

/* ---- UDP ----------------------------------------------------------------------------------- */

static void test_udp(const char *address) {
    int a = socket(SOCKET_UDP), b = socket(SOCKET_UDP), other = socket(SOCKET_UDP);
    struct net_address to_a = at(address, PORT), to_b = at(address, PORT + 1), from;
    static char big[2000];
    char text[32];
    check(bind(a, PORT) == 0 && bind(b, PORT + 1) == 0, "bind");
    check_error(bind(other, PORT), EADDRINUSE, "bind to a port in use");
    set_nonblock(a);
    check_error(recvfrom(a, text, sizeof(text), &from), EAGAIN, "recvfrom with nothing there");
    check(sendto(b, "one", 3, &to_a) == 3 && poll_one(a, POLLIN, 2000) == POLLIN, "sendto and poll");
    check(recvfrom(a, text, sizeof(text), &from) == 3 && same_address(&from, &to_b), "recvfrom says who sent it");
    check_error(write(b, "x", 1), EDESTADDRREQ, "write without connect");
    check(connect(b, &to_a) == 0 && write(b, "two", 3) == 3, "write after connect");
    check(poll_one(a, POLLIN, 2000) == POLLIN && read(a, text, sizeof(text)) == 3, "and it arrives");
    /* Connected: only the other end is heard. */
    check(sendto(other, "no", 2, &to_b) == 2 && sendto(a, "yes", 3, &to_b) == 3, "two senders");
    timeout(b, 2000);
    check(read(b, text, sizeof(text)) == 3 && memcmp(text, "yes", 3) == 0, "a connected socket hears only its peer");
    check_error(sendto(a, big, sizeof(big), &to_b), EMSGSIZE, "a datagram that is too long");
    check(sendto(a, big, 1400, &to_b) == 1400 && read(b, big, sizeof(big)) == 1400, "a long datagram");
    close(a);
    close(b);
    close(other);
}

static void test_options(void) {
    int u = socket(SOCKET_UDP), t = socket(SOCKET_TCP), on = 1, file = open("/", O_RDONLY);
    struct net_address all = at("255.255.255.255", 9);
    check_error(sendto(u, "x", 1, &all), EACCES, "a broadcast without SO_BROADCAST");
    check(setsockopt(u, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on)) == 0 && option_of(u, SOL_SOCKET, SO_BROADCAST) == 1,
          "SO_BROADCAST");
    int64_t sent = sendto(u, "x", 1, &all);
    check(sent == 1 || errno == ENETUNREACH, "a broadcast with it");        /* there may be no card */
    check(option_of(u, SOL_SOCKET, SO_TYPE) == SOCKET_UDP && option_of(t, SOL_SOCKET, SO_TYPE) == SOCKET_TCP, "SO_TYPE");
    check(setsockopt(t, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) == 0 && option_of(t, IPPROTO_TCP, TCP_NODELAY) == 1,
          "TCP_NODELAY");
    check_error(setsockopt(t, SOL_SOCKET, 999, &on, sizeof(on)), ENOPROTOOPT, "an unknown option");
    check_error(setsockopt(t, SOL_SOCKET, SO_BROADCAST, (void *)8, sizeof(on)), EFAULT, "an option from a bad address");
    check_error(setsockopt(file, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on)), ENOTSOCK, "an option of a file");
    check_error(shutdown(t, SHUT_WR), ENOTCONN, "shutdown before connect");
    all.family = 77;
    check_error(connect(t, &all), EAFNOSUPPORT, "an unknown kind of address");
    close(u);
    close(t);
    close(file);
}

static void test_ping(void) {
    static const char *const hosts[] = { "127.0.0.1", "127.1.2.3", "::1" };
    uint32_t ttl = 0;
    for (int i = 0; i < 3; i++) {
        struct net_address to = at(hosts[i], 0);
        check(ping_address(&to, 1000, &ttl) >= 0 && ttl > 0, hosts[i]);
    }
}

int main(int argc, char **argv) {
    uint64_t mib = 4;
    signal(SIGPIPE, SIG_IGN);
    if (argc >= 2 && strcmp(argv[1], "bulk") == 0 && (argc == 2 || (argc == 3 && parse_number(argv[2], &mib)))) {
        test_bulk("127.0.0.1", mib << 20);
        test_bulk("::1", mib << 20);
    } else if (argc == 1) {
        test_text();
        test_ping();
        test_tcp("127.0.0.1");
        test_tcp("::1");
        test_many();
        test_udp("127.0.0.1");
        test_udp("::1");
        test_options();
        test_bulk("127.0.0.1", mib << 20);
        test_bulk("::1", mib << 20);
    } else {
        fprintf(stderr, "Usage: nettest [bulk [MIB]]\n");
        return 2;
    }
    printf("nettest: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
