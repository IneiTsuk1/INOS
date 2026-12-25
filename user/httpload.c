/* httpload: ask a web server for one page again and again, over many
   connections at once, and say how many answers came each second (item 58).
     httpload [-c CONNECTIONS] [-t SECONDS] [-1] HOST PORT PATH
   -1 opens a new connection for every request, instead of keeping them. */
#include "libc.h"
#include "net.h"

#define MAX_CONNECTIONS 56
#define MAX_TIMES       65536           /* how many answers we keep the time of */
#define QUIET_MS        3000            /* no answer for so long: count it as failed */

enum phase { CLOSED, CONNECTING, ASKING, READING };

struct client {
    enum phase phase;
    int fd;
    size_t sent;                        /* of the request     */
    char head[1024];                    /* of the answer      */
    size_t got;
    bool in_body;
    bool until_close;                   /* it did not say how long the body is */
    bool last;                          /* the server closes after this one    */
    size_t left;                        /* of the body        */
    uint64_t began;                     /* us; when we asked  */
};

static struct client clients[MAX_CONNECTIONS];
static uint32_t times[MAX_TIMES];
static uint64_t answers, failures, wrong, bytes, opened;
static char request[512], buffer[65536];
static size_t request_length;
static struct net_address server;
static bool keep = true;

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static void hang_up(struct client *c) {
    if (c->phase != CLOSED) close(c->fd);
    c->phase = CLOSED;
}

static void failed(struct client *c) {
    failures++;
    hang_up(c);
}

static void ask(struct client *c) {
    c->phase = ASKING;
    c->sent = c->got = 0;
    c->in_body = c->until_close = c->last = false;
    c->began = now_us();
}

static bool dial(struct client *c) {
    int on = 1;
    c->fd = socket(SOCKET_TCP);
    if (c->fd < 0) return false;
    c->phase = CONNECTING;
    c->began = now_us();
    opened++;
    fcntl(c->fd, F_SETFL, O_NONBLOCK);
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    if (connect(c->fd, &server) == 0 || errno == EINPROGRESS) return true;
    failed(c);
    return false;
}

static void answered(struct client *c) {
    uint64_t took = now_us() - c->began;
    times[answers % MAX_TIMES] = took > UINT32_MAX ? UINT32_MAX : (uint32_t)took;
    answers++;
    if (keep && !c->until_close && !c->last) ask(c);
    else hang_up(c);
}

/* The head is complete: `end` is where the body starts in it. */
static bool read_head(struct client *c, size_t end) {
    int status = 0;
    c->head[end - 1] = '\0';
    if (sscanf(c->head, "HTTP/1.%*d %d", &status) != 1) return false;
    if (status != 200) wrong++;
    c->in_body = c->until_close = true;
    for (char *line = strchr(c->head, '\n'); line; line = strchr(line, '\n')) {
        line++;
        if (strncasecmp(line, "connection: close", 17) == 0) c->last = true;
        if (strncasecmp(line, "content-length:", 15) != 0) continue;
        c->left = strtoul(line + 15, NULL, 10);
        c->until_close = false;
    }
    return true;
}

/* `n` bytes of the body came. */
static void take_body(struct client *c, size_t n) {
    if (c->until_close) return;
    c->left -= n < c->left ? n : c->left;
    if (c->left == 0) answered(c);
}

static void connected(struct client *c, int events) {
    int error = 0;
    uint32_t size = sizeof(error);
    if (!(events & (POLLOUT | POLLERR | POLLHUP))) return;
    if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error) {
        failed(c);
        return;
    }
    uint64_t began = c->began;
    ask(c);
    c->began = began;                   /* connecting is a part of it */
}

/* Send the request. False if there is no room for the rest of it now. */
static bool send_request(struct client *c) {
    while (c->phase == ASKING) {
        ssize_t n = write(c->fd, request + c->sent, request_length - c->sent);
        if (n < 0 && errno == EAGAIN) return false;
        if (n < 0) {
            failed(c);
            return false;
        }
        c->sent += (size_t)n;
        if (c->sent == request_length) c->phase = READING;
    }
    return true;
}

/* Do what this connection can do now, until it would have to wait. */
static void go_on(struct client *c, int events) {
    if (c->phase == CONNECTING) connected(c, events);
    while (send_request(c) && c->phase == READING) {
        bool head = !c->in_body;
        ssize_t n = head ? read(c->fd, c->head + c->got, sizeof(c->head) - 1 - c->got) : read(c->fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EAGAIN) return;
        if (n == 0 && c->in_body && c->until_close) {
            answered(c);
            return;
        }
        if (n <= 0) {
            failed(c);
            return;
        }
        bytes += (uint64_t)n;
        if (!head) {
            take_body(c, (size_t)n);
            continue;
        }
        size_t before = c->got > 3 ? c->got - 3 : 0;
        c->got += (size_t)n;
        c->head[c->got] = '\0';
        char *end = strstr(c->head + before, "\r\n\r\n");
        if (end == NULL) {
            if (c->got < sizeof(c->head) - 1) continue;
            failed(c);
            return;
        }
        size_t body = (size_t)(end + 4 - c->head), extra = c->got - body;
        if (!read_head(c, body)) {
            failed(c);
            return;
        }
        take_body(c, extra);
    }
}

static int compare(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static void report(uint64_t us, int count) {
    size_t n = answers < MAX_TIMES ? (size_t)answers : MAX_TIMES;
    char address[INET_TEXT + 8];
    printf("%s, %d connections, %.1f s%s\n", address_port_text(&server, address), count, (double)us / 1e6,
           keep ? "" : ", a new connection for each request");
    printf("%lu answers, %lu failed, %lu not \"200 OK\", %lu connections opened\n", answers, failures, wrong, opened);
    printf("%.0f requests/s, %.2f MiB/s\n", (double)answers * 1e6 / (double)us, (double)bytes / 1048576 * 1e6 / (double)us);
    if (n == 0) return;
    qsort(times, n, sizeof(times[0]), compare);
    printf("an answer took: half under %.2f ms, 99%% under %.2f ms, the longest %.2f ms\n",
           times[n / 2] / 1000.0, times[n * 99 / 100] / 1000.0, times[n - 1] / 1000.0);
}

int main(int argc, char **argv) {
    uint64_t count = 16, seconds = 5, port;
    int option;
    bool ok = true;
    while ((option = getopt(argc, argv, "c:t:1")) != -1) {
        if (option == 'c') ok = ok && parse_number(optarg, &count) && count >= 1 && count <= MAX_CONNECTIONS;
        else if (option == 't') ok = ok && parse_number(optarg, &seconds) && seconds >= 1 && seconds <= 3600;
        else if (option == '1') keep = false;
        else ok = false;
    }
    if (!ok || argc - optind != 3 || !parse_number(argv[optind + 1], &port) || port == 0 || port > 65535 ||
        argv[optind + 2][0] != '/') {
        fprintf(stderr, "Usage: httpload [-c CONNECTIONS (1-%d)] [-t SECONDS] [-1] HOST PORT PATH\n", MAX_CONNECTIONS);
        return 2;
    }
    const char *error = resolve_address(argv[optind], &server);
    if (error) {
        fprintf(stderr, "httpload: %s: %s\n", argv[optind], error);
        return 1;
    }
    server.port = (uint16_t)port;
    int n = snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: %s\r\n\r\n",
                     argv[optind + 2], argv[optind], keep ? "keep-alive" : "close");
    if (n >= (int)sizeof(request)) {
        fprintf(stderr, "httpload: that path is too long\n");
        return 2;
    }
    request_length = (size_t)n;

    uint64_t start = now_us(), end = start + seconds * 1000000, now;
    while ((now = now_us()) < end) {
        struct pollfd fds[MAX_CONNECTIONS];
        struct client *who[MAX_CONNECTIONS];
        nfds_t used = 0;
        for (uint64_t i = 0; i < count; i++) {
            struct client *c = &clients[i];
            if (c->phase != CLOSED && now > c->began && now - c->began > QUIET_MS * 1000) failed(c);
            if (c->phase == CLOSED && !dial(c)) continue;
            who[used] = c;
            fds[used++] = (struct pollfd){ .fd = c->fd, .events = c->phase == READING ? POLLIN : POLLOUT };
        }
        if (used == 0) {                        /* refused each time: do not spin */
            if (answers == 0 && failures >= 3 * count) break;
            usleep(10 * 1000);
            continue;
        }
        if (poll(fds, used, 100) < 0) break;
        for (nfds_t i = 0; i < used; i++) if (fds[i].revents) go_on(who[i], fds[i].revents);
    }
    now = now_us();
    for (uint64_t i = 0; i < count; i++) hang_up(&clients[i]);
    report(now - start, (int)count);
    return answers > 0 && failures == 0 && wrong == 0 ? 0 : 1;
}
