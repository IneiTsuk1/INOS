#include "libc.h"
#include "fetch.h"
#include "net.h"

#define MAX_HEAD   16384                /* the lines before the page */
#define MAX_SENT_ON 6                   /* times that a server may send us elsewhere */
#define QUIET_MS   15000                /* a server that says nothing for so long: give up */
#define LOOK_MS    200                  /* how often we look whether we should stop */
#define CLOSE_MS   1000                 /* how long the server gets to close, once all is there */

static bool say(struct fetch *f, const char *problem) {
    snprintf(f->problem, sizeof(f->problem), "%s", problem);
    return false;
}

static bool room_for(struct fetch *f, size_t more) {
    if (f->length + more <= f->room) return true;
    size_t next = (f->length + more) * 2;
    uint8_t *data = realloc(f->data, next);
    if (data == NULL) return say(f, "There is not enough memory for it.");
    f->data = data;
    f->room = next;
    return true;
}

/* ---- Files ------------------------------------------------------------------------------- */

static const char *type_of(const char *path) {
    static const struct { const char *end, *type; } types[] = {
        { ".html", "text/html" }, { ".htm", "text/html" }, { ".png", "image/png" }, { ".bmp", "image/bmp" },
    };
    const char *dot = strrchr(path, '.');
    for (size_t i = 0; dot && i < sizeof(types) / sizeof(types[0]); i++) if (strcasecmp(dot, types[i].end) == 0) return types[i].type;
    return "text/plain";
}

/* "%20" is a space. */
static void plain_path(const char *path, char *out, size_t size) {
    size_t n = 0;
    for (; *path && *path != '?' && *path != '#' && n + 1 < size; path++) {
        if (path[0] == '%' && isxdigit((unsigned char)path[1]) && isxdigit((unsigned char)path[2])) {
            char digits[3] = { path[1], path[2], '\0' };
            out[n++] = (char)strtol(digits, NULL, 16);
            path += 2;
        } else out[n++] = *path;
    }
    out[n] = '\0';
}

static bool read_file(struct fetch *f, const struct url *url) {
    char path[PATH_MAX];
    struct stat st;
    ssize_t n = 0;
    plain_path(url->path, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    if (fd < 0) return say(f, strerror(errno));
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) say(f, "It is not a file.");
    while (!f->problem[0] && !f->stop && room_for(f, 65536) && (n = read(fd, f->data + f->length, 65536)) > 0) {
        f->length += (size_t)n;
        f->got = f->length;
        if (f->length > f->limit) say(f, "It is too large.");
    }
    if (n < 0) say(f, strerror(errno));
    close(fd);
    snprintf(f->type, sizeof(f->type), "%s", type_of(path));
    return f->problem[0] == '\0';
}

/* ---- HTTP (RFC 9112) -------------------------------------------------------------------------- */

/* Read some more behind what is there. 1: some came; 0: the server closed;
   -1: it did not, for `quiet` ms, or we should stop. */
static int read_some(struct fetch *f, int s, int quiet) {
    if (!room_for(f, 16384)) return -1;
    for (int waited = 0; !f->stop && waited < quiet; waited += LOOK_MS) {
        struct pollfd p = { .fd = s, .events = POLLIN };
        if (poll(&p, 1, LOOK_MS) <= 0) continue;
        ssize_t n = read(s, f->data + f->length, 16384);
        if (n < 0) {
            say(f, "The connection was broken.");
            return -1;
        }
        f->length += (size_t)n;
        f->got = f->length;
        return n > 0;
    }
    if (!f->stop) say(f, "The server does not answer.");
    return -1;
}

/* What a header says, without the spaces around it. False if it is not there. */
static bool header(const char *head, const char *name, char *out, size_t size) {
    size_t n = strlen(name);
    for (const char *line = strchr(head, '\n'); line; line = strchr(line, '\n')) {
        line++;
        if (strncasecmp(line, name, n) != 0 || line[n] != ':') continue;
        const char *value = line + n + 1 + strspn(line + n + 1, " \t");
        size_t length = strcspn(value, "\r\n");
        while (length > 0 && value[length - 1] == ' ') length--;
        if (length >= size) return false;
        memcpy(out, value, length);
        out[length] = '\0';
        return true;
    }
    return false;
}

/* The page came in parts, each with its length before it: put them together. */
static bool join_parts(struct fetch *f) {
    size_t at = 0, to = 0;
    for (;;) {
        size_t part = 0, digits = 0;
        for (; at < f->length && isxdigit(f->data[at]) && digits < 8; at++, digits++) {
            int c = tolower(f->data[at]);
            part = part * 16 + (size_t)(isdigit(c) ? c - '0' : c - 'a' + 10);
        }
        while (at < f->length && f->data[at] != '\n') at++;
        if (digits == 0 || at == f->length) return say(f, "The server's answer is damaged.");
        at++;
        if (part == 0) break;
        if (part > f->length - at) return say(f, "It did not arrive in full.");
        memmove(f->data + to, f->data + at, part);
        to += part;
        at += part;
        while (at < f->length && (f->data[at] == '\r' || f->data[at] == '\n')) at++;
    }
    f->length = to;
    return true;
}

static bool send_request(int s, const struct url *url) {
    char request[URL_MAX + 512], port[8] = "";
    if (url->port != 80) snprintf(port, sizeof(port), ":%d", url->port);
    int n = snprintf(request, sizeof(request), "GET %.*s HTTP/1.1\r\nHost: %s%s\r\nUser-Agent: inos\r\n"
                     "Accept: text/html, text/*, image/png, image/bmp, */*;q=0.1\r\nConnection: close\r\n\r\n",
                     (int)strcspn(url->path, "#"), url->path, url->host, port);
    return n < (int)sizeof(request) && write(s, request, (size_t)n) == n;
}

/* Read the answer. `to`: "", or the address where the server sends us. */
static bool read_answer(struct fetch *f, int s, char to[URL_MAX]) {
    char value[URL_MAX], *head = NULL;
    size_t end = 0, wanted = SIZE_MAX;
    int got = 1;
    while (end == 0) {
        if ((got = read_some(f, s, QUIET_MS)) < 0) return false;
        for (size_t i = 3; i < f->length && i < MAX_HEAD && end == 0; i++) {
            if (memcmp(f->data + i - 3, "\r\n\r\n", 4) == 0) end = i + 1;
        }
        if (end == 0 && (got == 0 || f->length >= MAX_HEAD)) return say(f, "The server did not answer as a web server does.");
    }
    head = malloc(end + 1);
    if (head == NULL) return say(f, "There is not enough memory for it.");
    memcpy(head, f->data, end);
    head[end] = '\0';
    memmove(f->data, f->data + end, f->length - end);
    f->length -= end;
    bool ok = sscanf(head, "HTTP/1.%*d %d", &f->status) == 1;
    if (!ok) say(f, "The server did not answer as a web server does.");
    to[0] = '\0';
    if (f->status >= 301 && f->status <= 308 && header(head, "Location", value, sizeof(value)) && !url_join(f->url, value, to)) to[0] = '\0';
    bool parts = header(head, "Transfer-Encoding", value, sizeof(value)) && strcasecmp(value, "identity") != 0;
    if (!parts && header(head, "Content-Length", value, sizeof(value)) && isdigit((unsigned char)value[0])) wanted = strtoul(value, NULL, 10);
    if (ok && header(head, "Content-Encoding", value, sizeof(value)) && strcasecmp(value, "identity") != 0) {
        ok = say(f, "It is packed in a way that this browser does not know.");
    }
    f->latin = false;
    if (!header(head, "Content-Type", value, sizeof(value))) strcpy(value, "text/html");
    for (char *c = value; *c; c++) *c = (char)tolower((unsigned char)*c);
    if (strstr(value, "8859-1") || strstr(value, "1252")) f->latin = true;
    value[strcspn(value, "; ")] = '\0';
    snprintf(f->type, sizeof(f->type), "%.63s", value);
    free(head);
    while (ok && got > 0 && f->length < wanted) {
        if (f->length > f->limit) ok = say(f, "It is too large.");
        else if ((got = read_some(f, s, QUIET_MS)) < 0) ok = false;
    }
    if (ok && f->length > f->limit) ok = say(f, "It is too large.");
    if (ok && wanted != SIZE_MAX && f->length < wanted) ok = say(f, "It did not arrive in full.");
    if (!ok) return false;
    if (wanted != SIZE_MAX) {
        /* Let the server close first: the side that does has to remember the
           connection for a while, and the kernel has only a few. */
        if (got > 0 && f->length == wanted && read_some(f, s, CLOSE_MS) < 0) f->problem[0] = '\0';
        f->length = wanted;
    }
    return !parts || join_parts(f);
}

static bool get(struct fetch *f, const struct url *url, char to[URL_MAX]) {
    struct net_address address = { 0, (uint16_t)url->port, 0 };
    const char *wrong = resolve(url->host, &address.ip);
    if (wrong) {
        snprintf(f->problem, sizeof(f->problem), "%.100s was not found: %s.", url->host, wrong);
        return false;
    }
    int s = socket(SOCKET_TCP);
    if (s < 0) return say(f, "This program may not use the network.");
    bool ok = false;
    if (f->stop) say(f, "Stopped.");
    else if (connect(s, &address) < 0) snprintf(f->problem, sizeof(f->problem), "%.100s does not answer.", url->host);
    else if (!send_request(s, url)) say(f, "The connection was broken.");
    else ok = read_answer(f, s, to);
    close(s);
    return ok;
}

static void *work(void *arg) {
    struct fetch *f = arg;
    char to[URL_MAX];
    for (int times = 0; ; times++) {
        struct url url;
        to[0] = '\0';
        f->length = 0;
        if (!url_parse(f->url, &url)) say(f, "That is not an address.");
        else if (strcmp(url.scheme, "http") == 0) get(f, &url, to);
        else if (strcmp(url.scheme, "https") == 0) say(f, "This browser cannot open https pages yet, only http.");
        else if (strcmp(url.scheme, "file") != 0) snprintf(f->problem, sizeof(f->problem), "This browser cannot open %s: addresses.", url.scheme);
        else if (f->web || url.host[0]) say(f, "A page on the web may not open files on this computer.");
        else read_file(f, &url);
        if (f->problem[0] || to[0] == '\0' || f->stop) break;
        if (times == MAX_SENT_ON) {
            say(f, "The server sends us from one address to the next, without end.");
            break;
        }
        if (strchr(to, '#') == NULL && strchr(f->url, '#')) {       /* the place on the page stays */
            const char *place = strchr(f->url, '#');
            if (strlen(to) + strlen(place) < URL_MAX) strcat(to, place);
        }
        strcpy(f->url, to);
        f->web = true;
    }
    if (f->stop) say(f, "Stopped.");
    __atomic_store_n(&f->ended, true, __ATOMIC_RELEASE);
    return NULL;
}

/* ---- The program's side --------------------------------------------------------------------------- */

static struct fetch *dropped;           /* still running, but nobody waits for them */

static void end(struct fetch *f) {
    pthread_join(f->thread, NULL);
    free(f->data);
    free(f);
}

static void end_dropped(void) {
    for (struct fetch **at = &dropped; *at; ) {
        struct fetch *f = *at;
        if (!fetch_ended(f)) {
            at = &f->next;
            continue;
        }
        *at = f->next;
        end(f);
    }
}

struct fetch *fetch_start(const char *url, size_t limit, bool web) {
    end_dropped();
    struct fetch *f = calloc(1, sizeof(*f));
    if (f == NULL) return NULL;
    snprintf(f->url, sizeof(f->url), "%s", url);
    f->limit = limit;
    f->web = web;
    if (pthread_create(&f->thread, NULL, work, f) != 0) {
        free(f);
        return NULL;
    }
    return f;
}

bool fetch_ended(const struct fetch *f) {
    return __atomic_load_n(&f->ended, __ATOMIC_ACQUIRE);
}

void fetch_drop(struct fetch *f) {
    if (f == NULL) return;
    f->stop = true;
    f->next = dropped;
    dropped = f;
    end_dropped();
}
