/* httpd: the web server from step 49, now a user program (step 51).
   "service start httpd" runs it in the background. It serves the files in
   /www on TCP port 80, to many clients at once (item 58): one loop around
   poll, with every connection non-blocking. A connection stays open for more
   requests (HTTP/1.1 keep-alive), and small files stay in memory. */
#include "libc.h"
#include "caps.h"
#include "net.h"
#include "service.h"

#define MAX_CONNECTIONS 48              /* of the 64 files a program may have open */
#define REQUEST_MAX     4096            /* a request's line and headers */
#define HEAD_MAX        256
#define OUT_SIZE        65536           /* the most that one write sends */
#define QUIET_MS        10000           /* a client that does nothing for so long: close */
#define LINGER_MS       2000            /* after an error: let the client read it first */
#define KEEP_FILES      16              /* files kept in memory ...      */
#define KEEP_SIZE       (64 * 1024)     /* ... if they are no bigger than this */
#define KEEP_MS         1000            /* how long before we look whether a file changed */

struct kept_file {
    char path[160];                     /* "": this place is free */
    char *data;
    size_t size;
    struct stat about;                  /* as it was when we read it  */
    uint64_t looked;                    /* uptime of the last look    */
    uint64_t used;
    int readers;                        /* connections that send it   */
};

enum phase { FREE, READING, SENDING, LINGERING };

struct connection {
    enum phase phase;
    int fd;
    struct net_address from;
    uint64_t since;                     /* uptime of the last progress */
    char request[REQUEST_MAX];
    size_t got;
    bool keep_open;                     /* after this answer */
    /* The answer: a head, then what it is about: a kept file, an open file,
       or `text` (made for this answer alone). */
    char head[HEAD_MAX];
    size_t head_length;
    struct kept_file *kept;
    int file;                           /* or -1 */
    char text[512];
    size_t body_length;
    size_t sent;                        /* of head and body together */
};

static struct connection connections[MAX_CONNECTIONS];
static struct kept_file files[KEEP_FILES];
static char out[OUT_SIZE];
static uint64_t requests;
static int busy;                        /* connections in use */

/* ---- The log: a line per request ------------------------------------------------- */

/* Lines are collected while there is work, and written when there is none.
   Under load there are too many to read, and writing them would take longer
   than the answers: then they are counted. */
#define LOG_LINES 20                    /* a second */
static char log_text[4096];
static size_t log_length;
static uint64_t log_second, log_lines, log_left_out;

static void log_flush(void) {
    if (log_length) write(STDOUT_FILENO, log_text, log_length);
    log_length = 0;
}

static void log_request(const struct connection *c, const char *path, const char *status, uint64_t now) {
    if (now / 1000 != log_second) {
        log_second = now / 1000;
        log_lines = 0;
        if (log_left_out && sizeof(log_text) - log_length > 100) {
            log_length += (size_t)snprintf(log_text + log_length, sizeof(log_text) - log_length,
                                           "httpd: ... and %lu more requests\n", log_left_out);
            log_left_out = 0;
        }
    }
    if (log_lines++ >= LOG_LINES) {
        log_left_out++;
        return;
    }
    char address[INET_TEXT], shown[64];
    size_t n = 0;
    for (; path[n] && n + 1 < sizeof(shown); n++) {     /* the client chose these characters */
        shown[n] = path[n] > ' ' && path[n] < 127 ? path[n] : '?';
    }
    shown[n] = '\0';
    if (sizeof(log_text) - log_length < 200) log_flush();
    log_length += (size_t)snprintf(log_text + log_length, sizeof(log_text) - log_length, "httpd: %s GET %s %s\n",
                                   address_text(&c->from, address), shown, status);
}

/* ---- Files ------------------------------------------------------------------------- */

static bool ends_with(const char *text, const char *end) {
    size_t a = strlen(text), b = strlen(end);
    return a >= b && strcmp(text + a - b, end) == 0;
}

static const char *content_type(const char *path) {
    static const struct { const char *end, *type; } types[] = {
        { ".html", "text/html; charset=utf-8" }, { ".css", "text/css" }, { ".txt", "text/plain; charset=utf-8" },
        { ".png", "image/png" }, { ".bmp", "image/bmp" },
    };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (ends_with(path, types[i].end)) return types[i].type;
    }
    return "application/octet-stream";
}

static bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_ino == b->st_ino && a->st_size == b->st_size && a->st_mtime == b->st_mtime;
}

/* The kept copy of `path`, if there is one that is still right. */
static struct kept_file *find_kept(const char *path, uint64_t now) {
    for (int i = 0; i < KEEP_FILES; i++) {
        struct kept_file *k = &files[i];
        struct stat about;
        if (strcmp(k->path, path) != 0) continue;
        if (now - k->looked >= KEEP_MS) {
            if (stat(path, &about) < 0 || !same_file(&about, &k->about)) {
                k->path[0] = '\0';              /* who sends it now still may */
                return NULL;
            }
            k->looked = now;
        }
        k->used = now;
        return k;
    }
    return NULL;
}

/* Keep the open file `fd` in memory, in the place of the one that was not
   used for longest. NULL if there is no room, or it cannot be read. */
static struct kept_file *keep_file(const char *path, int fd, const struct stat *about, uint64_t now) {
    struct kept_file *k = NULL;
    size_t size = (size_t)about->st_size, got = 0;
    if (size > KEEP_SIZE || strlen(path) >= sizeof(k->path)) return NULL;
    /* Times are in seconds: a file that changed just now could change again
       without its time telling. */
    if (time(NULL) - about->st_mtime < 2) return NULL;
    for (int i = 0; i < KEEP_FILES; i++) {
        if (files[i].readers == 0 && (k == NULL || !files[i].path[0] || (k->path[0] && files[i].used < k->used))) k = &files[i];
    }
    char *data = k ? malloc(size + 1) : NULL;
    if (data == NULL) return NULL;
    while (got < size) {
        ssize_t n = read(fd, data + got, size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    if (got != size) {
        free(data);
        lseek(fd, 0, SEEK_SET);
        return NULL;
    }
    free(k->data);
    k->data = data;
    k->size = size;
    k->about = *about;
    k->looked = k->used = now;
    strcpy(k->path, path);
    return k;
}

/* ---- Answers ------------------------------------------------------------------------- */

/* Get the answer ready: its head, with how long the body is. With that the
   client knows where it ends, and the connection can stay open. */
static void answer(struct connection *c, const char *status, const char *type, size_t length) {
    c->head_length = (size_t)snprintf(c->head, sizeof(c->head),
        "HTTP/1.1 %s\r\nServer: inos httpd\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: %s\r\n\r\n",
        status, type, length, c->keep_open ? "keep-alive" : "close");
    c->body_length = length;
    c->sent = 0;
    c->phase = SENDING;
}

static const char *answer_text(struct connection *c, const char *status, const char *type) {
    answer(c, status, type, strlen(c->text));
    return status;
}

static const char *answer_error(struct connection *c, const char *status, const char *text) {
    snprintf(c->text, sizeof(c->text), "%s\n", text);
    return answer_text(c, status, "text/plain; charset=utf-8");
}

/* An answer to something that we could not follow to its end: where the next
   request would begin is not known, so there is none. */
static const char *answer_last(struct connection *c, const char *status, const char *text) {
    c->keep_open = false;
    return answer_error(c, status, text);
}

/* GET /status: made fresh for each request. */
static const char *answer_status(struct connection *c) {
    snprintf(c->text, sizeof(c->text),
             "<!DOCTYPE html>\n<title>inos status</title>\n<h1>inos is up</h1>\n<ul>\n"
             "<li>Up for %lu seconds</li>\n<li>%lu requests served</li>\n<li>%d connections open</li>\n"
             "<li>Served by a user program, thread %d</li>\n</ul>\n",
             uptime() / 1000, requests, busy, getpid());
    return answer_text(c, "200 OK", "text/html; charset=utf-8");
}

/* GET /path: the file /www/path. A path ending in / means its index.html. */
static const char *answer_file(struct connection *c, const char *path, uint64_t now) {
    char full[160];
    struct stat about;
    if (strlen(path) > 140) return answer_error(c, "414 URI Too Long", "That path is too long.");
    snprintf(full, sizeof(full), "/www%s%s", path, ends_with(path, "/") ? "index.html" : "");
    c->kept = find_kept(full, now);
    if (c->kept == NULL) {
        int file = open(full, O_RDONLY);
        if (file < 0 && (errno == EMFILE || errno == ENOMEM)) return answer_error(c, "503 Service Unavailable", "Too busy.");
        if (file < 0 || fstat(file, &about) < 0 || !S_ISREG(about.st_mode)) {
            if (file >= 0) close(file);
            return answer_error(c, "404 Not Found", "No such page.");
        }
        c->kept = keep_file(full, file, &about, now);
        if (c->kept) close(file);
        else c->file = file;
    }
    size_t size = c->kept ? c->kept->size : (size_t)about.st_size;
    if (c->kept) c->kept->readers++;
    answer(c, "200 OK", content_type(full), size);
    return "200 OK";
}

/* Does the header `name` (in lower case, with its ':') say `value`? With
   value NULL: is it there? */
static bool header_says(const char *head, const char *name, const char *value) {
    size_t n = strlen(name);
    for (const char *line = strstr(head, "\r\n"); line; line = strstr(line, "\r\n")) {
        line += 2;
        if (strncasecmp(line, name, n) != 0) continue;
        if (value == NULL) return true;
        const char *at = line + n + strspn(line + n, " \t");
        return strncasecmp(at, value, strlen(value)) == 0;
    }
    return false;
}

/* Answer the request in c->request, whose head ends at `end` (with a '\0'
   there). It changes the text. */
static void take_request(struct connection *c, uint64_t now) {
    const char *path = "", *status;
    char *start = c->request, *line_end = strstr(start, "\r\n");
    bool head_only = strncmp(start, "HEAD ", 5) == 0;
    requests++;
    /* The first line is "METHOD /path HTTP/1.1". */
    char *space = strchr(start, ' '), *version = space ? strchr(space + 1, ' ') : NULL;
    if (version == NULL || version > line_end || strncmp(version, " HTTP/1.", 8) != 0) {
        status = answer_last(c, "400 Bad Request", "That was not a request I understand.");
    } else if (!head_only && strncmp(start, "GET ", 4) != 0) {
        status = answer_last(c, "501 Not Implemented", "Only GET and HEAD work here.");
    } else if (header_says(line_end, "content-length:", NULL) || header_says(line_end, "transfer-encoding:", NULL)) {
        /* A body would be taken for the next request. */
        status = answer_last(c, "400 Bad Request", "A request for a page has no body.");
    } else {
        bool newer = version[8] != '0';         /* HTTP/1.1 stays open unless told otherwise */
        c->keep_open = newer ? !header_says(line_end, "connection:", "close") : header_says(line_end, "connection:", "keep-alive");
        *version = '\0';
        path = space + 1;
        space[1 + strcspn(space + 1, "?#")] = '\0';
        /* No ".." in paths: nobody gets out of /www. */
        if (path[0] != '/') status = answer_error(c, "400 Bad Request", "Paths start with /.");
        else if (strstr(path, "..")) status = answer_error(c, "403 Forbidden", "No.");
        else if (strcmp(path, "/status") == 0) status = answer_status(c);
        else status = answer_file(c, path, now);
        if (head_only) c->body_length = 0;
    }
    log_request(c, path, status, now);
}

/* ---- Connections ------------------------------------------------------------------------ */

static void answer_done(struct connection *c) {
    if (c->kept) c->kept->readers--;
    if (c->file >= 0) close(c->file);
    c->kept = NULL;
    c->file = -1;
}

static void end_connection(struct connection *c) {
    answer_done(c);
    close(c->fd);
    c->phase = FREE;
    busy--;
}

/* A complete request in what arrived? Then answer it, and move what follows
   it (the client need not wait for the answer) to the front. */
static bool next_request(struct connection *c, uint64_t now) {
    c->request[c->got] = '\0';
    char *end = strstr(c->request, "\r\n\r\n");
    if (end == NULL) {
        if (c->got < REQUEST_MAX - 1 && strlen(c->request) == c->got) return false;
        answer_last(c, "400 Bad Request", "That was not a request I understand.");      /* too long, or not text */
        log_request(c, "", "400 Bad Request", now);
        c->got = 0;
        return true;
    }
    size_t used = (size_t)(end + 4 - c->request);
    end[2] = '\0';                              /* the last header keeps its line end */
    take_request(c, now);
    memmove(c->request, c->request + used, c->got - used);
    c->got -= used;
    return true;
}

/* Put the next part of the answer into `out`: the end of the head and the
   beginning of the body together, so that a small page is one packet.
   Returns how many bytes, or -1 if the file cannot be read. */
static ssize_t next_part(struct connection *c) {
    size_t n = 0, at = c->sent;
    if (at < c->head_length) {
        n = c->head_length - at;
        memcpy(out, c->head + at, n);
        at = c->head_length;
    }
    at -= c->head_length;
    size_t more = c->body_length - at;
    if (more > sizeof(out) - n) more = sizeof(out) - n;
    if (more == 0) return (ssize_t)n;
    if (c->file < 0) {
        memcpy(out + n, (c->kept ? c->kept->data : c->text) + at, more);
        return (ssize_t)(n + more);
    }
    if (lseek(c->file, (off_t)at, SEEK_SET) < 0) return -1;
    ssize_t got = read(c->file, out + n, more);
    return got <= 0 ? -1 : (ssize_t)n + got;            /* 0: it became shorter */
}

/* Send what the connection has room for. False when it is over. */
static bool send_answer(struct connection *c, uint64_t now) {
    while (c->sent < c->head_length + c->body_length) {
        ssize_t n = next_part(c);
        if (n < 0) return false;
        ssize_t done = write(c->fd, out, (size_t)n);
        if (done < 0) return errno == EAGAIN || errno == EINTR;
        c->sent += (size_t)done;
        c->since = now;
        if (done < n) return true;              /* full: poll says when to go on */
    }
    answer_done(c);
    c->phase = READING;
    if (c->keep_open) return true;
    /* Say that this was all, and wait for the client to close: if we closed
       with something of theirs unread, they could lose the answer. */
    c->phase = LINGERING;
    return shutdown(c->fd, SHUT_WR) == 0;
}

/* Something may have changed for this connection. False when it is over. */
static bool serve(struct connection *c, int events, uint64_t now) {
    if (events & (POLLERR | POLLNVAL)) return false;
    if (c->phase == LINGERING) {
        ssize_t n = read(c->fd, out, sizeof(out));
        return n > 0 || (n < 0 && errno == EAGAIN);
    }
    if (c->phase == READING) {
        ssize_t n = read(c->fd, c->request + c->got, REQUEST_MAX - 1 - c->got);
        if (n == 0) return false;               /* they closed */
        if (n < 0) return errno == EAGAIN || errno == EINTR;
        c->got += (size_t)n;
        c->since = now;
        if (!next_request(c, now)) return true;
    }
    for (;;) {
        if (!send_answer(c, now)) return false;
        if (c->phase != READING || !next_request(c, now)) return true;
    }
}

/* Room for one more: a free place, or that of the client that has been
   waiting longest between two requests. */
static struct connection *find_place(void) {
    struct connection *idle = NULL;
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        struct connection *c = &connections[i];
        if (c->phase == FREE) return c;
        if (c->phase == READING && c->got == 0 && (idle == NULL || c->since < idle->since)) idle = c;
    }
    if (idle) end_connection(idle);
    return idle;
}

/* Take every connection that waits, as long as there is room. */
static void take_connections(int server, uint64_t now) {
    do {
        struct net_address from;
        struct connection *c = find_place();
        int fd = c ? accept(server, &from) : -1;
        if (fd < 0) return;                     /* no more; or out of memory: later */
        fcntl(fd, F_SETFL, O_NONBLOCK);
        int on = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));      /* each write is a whole answer */
        c->phase = READING;
        c->fd = fd;
        c->from = from;
        c->since = now;
        c->got = 0;
        c->file = -1;
        c->kept = NULL;
        busy++;
        if (!serve(c, 0, now)) end_connection(c);       /* the request is often there already */
    } while (busy < MAX_CONNECTIONS);
}

/* With the port ours, we need nothing that root has: only to read what
   everyone may read, and to talk to our clients. Whoever finds a mistake in
   this program gets no more than that. */
static bool give_up_root(void) {
    const struct passwd *nobody = getpwnam("nobody");
    if (geteuid() == 0 && (nobody == NULL || setgid(nobody->pw_gid) < 0 || setuid(nobody->pw_uid) < 0)) return false;
    return caps_limit(0) == 0 && deny(DENY_ALL & ~DENY_NETWORK, 0) >= 0;
}

int main(void) {
    int server = socket(SOCKET_TCP);
    if (server < 0 || bind(server, 80) < 0 || listen(server) < 0 || fcntl(server, F_SETFL, O_NONBLOCK) < 0) {
        print_error("httpd: cannot listen on port 80 (is another httpd running?)\n");
        return 1;
    }
    if (!give_up_root()) {
        print_error("httpd: cannot become nobody\n");
        return 1;
    }
    print("httpd: serving /www on port 80\n");
    service_ready();
    for (;;) {
        struct pollfd fds[MAX_CONNECTIONS + 1];
        struct connection *who[MAX_CONNECTIONS + 1];
        int count = 0;
        bool room = busy < MAX_CONNECTIONS;
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            struct connection *c = &connections[i];
            if (c->phase == FREE) continue;
            if (c->phase == READING && c->got == 0) room = true;        /* could make way */
            who[count] = c;
            fds[count++] = (struct pollfd){ .fd = c->fd, .events = c->phase == SENDING ? POLLOUT : POLLIN };
        }
        int clients = count;
        if (room) fds[count++] = (struct pollfd){ .fd = server, .events = POLLIN };
        int ready = log_length ? poll(fds, (nfds_t)count, 0) : 0;
        if (ready == 0) {
            log_flush();
            ready = poll(fds, (nfds_t)count, busy ? 1000 : -1);
        }
        uint64_t now = uptime();
        if (ready < 0) {
            if (errno != EINTR) usleep(100 * 1000);     /* out of memory: wait a bit */
            continue;
        }
        for (int i = 0; i < clients; i++) {
            struct connection *c = who[i];
            uint64_t patience = c->phase == LINGERING ? LINGER_MS : QUIET_MS;
            if (fds[i].revents ? !serve(c, fds[i].revents, now) : now - c->since > patience) end_connection(c);
        }
        if (count > clients && fds[clients].revents) take_connections(server, now);
    }
}
