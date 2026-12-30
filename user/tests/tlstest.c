/* tlstest: tests of https that need nobody else (docs/tls.md): the authorities
   are there, random numbers look random, and servers that do not speak TLS
   get nowhere. What a real server does is tested from outside, by
   test_https in tests/hwtest.py.
   tlstest relay IP PORT: what comes to port 443 of this computer goes there
   and back, so that test_https has a server with a name: localhost. */
#include "libc.h"
#include <pthread.h>
#include "net.h"
#include "stream.h"

static int failed;

static void check(const char *what, bool ok) {
    printf("  %-60s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failed++;
}

/* ---- Random numbers --------------------------------------------------------- */

/* No test can say that numbers are random, only that they are not: a bit that
   is more often set than not, or a number that comes twice. */
static void test_random(void) {
    static uint8_t bytes[65536];
    static int seen[256];
    int set = 0;
    bool ok = true, twice = false;
    for (size_t at = 0; at < sizeof(bytes); at += 256) ok = ok && getrandom(bytes + at, 256, 0) == 256;
    check("64 KiB of random numbers", ok);
    for (size_t i = 0; i < sizeof(bytes); i++) {
        set += __builtin_popcount(bytes[i]);
        seen[bytes[i]]++;
    }
    /* Of 524288 bits half are set, give or take 362; six times that is one failure in 500 million. */
    check("as many ones as zeros", abs(set - 262144) < 2172);
    double chi = 0;
    for (int i = 0; i < 256; i++) chi += (seen[i] - 256.0) * (seen[i] - 256.0) / 256.0;
    check("each byte about as often as another", chi > 130 && chi < 420);
    for (size_t i = 16; i < sizeof(bytes); i += 16) twice = twice || memcmp(bytes, bytes + i, 16) == 0;
    check("nothing comes again", !twice);
}

/* ---- Servers that are none ----------------------------------------------------- */

enum { TALKS_HTTP, SAYS_NOTHING, LEAVES };
static struct { int listener, port, kind; volatile bool done; } server;
static volatile bool stop;                      /* as if somebody had pressed Stop */

static void *serve(void *unused) {
    (void)unused;
    struct net_address from;
    int s = accept(server.listener, &from);
    if (s < 0) return NULL;
    char buffer[2048];
    if (server.kind != LEAVES) read(s, buffer, sizeof(buffer));
    if (server.kind == TALKS_HTTP) {
        static const char answer[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
        write(s, answer, sizeof(answer) - 1);
    }
    if (server.kind == SAYS_NOTHING) {
        usleep(300000);
        stop = true;
        while (!server.done) usleep(20000);
    }
    close(s);
    return NULL;
}

static bool refuses(int kind, const char *why) {
    char problem[200] = "";
    pthread_t thread;
    server.kind = kind;
    server.done = stop = false;
    server.listener = socket(SOCKET_TCP);
    if (server.listener < 0 || bind(server.listener, (uint16_t)server.port) < 0 || listen(server.listener) < 0) return false;
    if (pthread_create(&thread, NULL, serve, NULL) != 0) return false;
    struct stream *s = stream_open("127.0.0.1", server.port, true, &stop, problem, sizeof(problem), NULL);
    server.done = true;
    pthread_join(thread, NULL);
    close(server.listener);
    server.port++;
    if (s == NULL && strstr(problem, why)) return true;
    printf("  it said: %s\n", problem);
    stream_close(s);
    return false;
}

/* ---- The relay --------------------------------------------------------------------- */

struct pair { int from, to; };

static void *pass_on(void *arg) {
    struct pair *p = arg;
    char buffer[4096];
    ssize_t n;
    while ((n = read(p->from, buffer, sizeof(buffer))) > 0 && write(p->to, buffer, (size_t)n) == n) { }
    shutdown(p->to, SHUT_WR);
    return NULL;
}

static int relay(const char *ip, const char *port) {
    struct net_address to, from;
    int listener = socket(SOCKET_TCP);
    if (!parse_address(ip, &to) || bind(listener, 443) < 0 || listen(listener) < 0) return 1;
    to.port = (uint16_t)atoi(port);
    printf("tlstest: relay on port 443\n");
    for (;;) {
        int in = accept(listener, &from), out = socket(SOCKET_TCP);
        if (in < 0) return 1;
        if (connect(out, &to) == 0) {
            struct pair there = { in, out }, back = { out, in };
            pthread_t thread;
            if (pthread_create(&thread, NULL, pass_on, &there) == 0) {
                pass_on(&back);
                pthread_join(thread, NULL);
            }
        }
        close(in);
        close(out);
    }
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "relay") == 0) return relay(argv[2], argv[3]);
    test_random();
    int count = stream_authorities();
    printf("  %d authorities\n", count);
    check("Mozilla's authorities can be read", count > 80);
    server.port = 4430;
    check("a server that speaks http is no https server", refuses(TALKS_HTTP, "No secure connection"));
    check("one that hangs up", refuses(LEAVES, "ended the connection"));
    check("one that says nothing, until somebody stops it", refuses(SAYS_NOTHING, "Stopped"));
    char problem[200];
    bool refused = false;
    struct stream *s = stream_open("127.0.0.1", 4499, true, NULL, problem, sizeof(problem), &refused);
    check("nobody there", s == NULL && refused);
    printf("tlstest: %s\n", failed ? "FAILED" : "all ok");
    return failed ? 1 : 0;
}
