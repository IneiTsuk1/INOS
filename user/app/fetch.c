/* Getting files from where a catalogue is: a folder, or a web server. Nothing
   that comes is trusted here: whoever asked checks the signature. So plain
   http will do; with https nobody on the way sees what is fetched either. */
#include "app.h"
#include "stream.h"

#define QUIET_MS 15000                  /* a server that says nothing for so long: give up */
#define HEAD_MAX 8192

/* What is still to be written, and to where. */
struct sink {
    int fd;
    uint64_t left;                      /* it may still get so many bytes */
};

static const char *put(struct sink *s, const char *data, size_t n) {
    if (n > s->left) return "it is bigger than it should be";
    s->left -= n;
    while (n > 0) {
        ssize_t w = write(s->fd, data, n);
        if (w <= 0) return strerror(w < 0 ? errno : ENOSPC);
        data += w;
        n -= (size_t)w;
    }
    return NULL;
}

static const char *copy_from(const char *path, struct sink *out) {
    char buffer[8192];
    const char *problem = NULL;
    struct stat st;
    ssize_t n = 0;
    int in = open(path, O_RDONLY | O_CLOEXEC);
    if (in < 0) return strerror(errno);
    if (fstat(in, &st) < 0 || !S_ISREG(st.st_mode)) problem = "it is not a file";
    while (problem == NULL && (n = read(in, buffer, sizeof(buffer))) > 0) problem = put(out, buffer, (size_t)n);
    if (n < 0) problem = strerror(errno);
    close(in);
    return problem;
}

/* ---- HTTP (RFC 9112), as little of it as this needs --------------------------------------- */

/* "https://HOST:PORT/PATH". */
static bool take_apart(const char *address, bool *secure, char *host, size_t host_size, int *port, const char **path) {
    *secure = strncmp(address, "https://", 8) == 0;
    address += *secure ? 8 : 7;
    size_t n = strcspn(address, ":/");
    uint64_t number = *secure ? 443 : 80;
    if (n == 0 || n >= host_size) return false;
    snprintf(host, host_size, "%.*s", (int)n, address);
    address += n;
    if (*address == ':') {
        char *end;
        number = strtoul(address + 1, &end, 10);
        if (end == address + 1 || number == 0 || number > 65535) return false;
        address = end;
    }
    if (*address != '\0' && *address != '/') return false;
    *port = (int)number;
    *path = address;
    return true;
}

/* How long the head of the answer is, with the empty line after it; 0: there is no end yet. */
static size_t head_length(const char *data, size_t length) {
    for (size_t i = 3; i < length; i++) if (memcmp(data + i - 3, "\r\n\r\n", 4) == 0) return i + 1;
    return 0;
}

static bool content_length(const char *head, uint64_t *out) {
    static const char name[] = "\ncontent-length:";
    for (const char *p = strchr(head, '\n'); p; p = strchr(p + 1, '\n')) {
        if (strncasecmp(p, name, strlen(name)) != 0) continue;
        *out = strtoull(p + strlen(name), NULL, 10);
        return true;
    }
    return false;
}

static const char *read_answer(struct stream *s, struct sink *out) {
    static char buffer[HEAD_MAX + 1], problem[48];
    size_t length = 0, head = 0;
    uint64_t wanted = 0;
    int status = 0;
    while (head == 0) {
        ssize_t n = length < HEAD_MAX ? stream_read(s, buffer + length, HEAD_MAX - length, QUIET_MS) : 0;
        if (n <= 0) return "the server does not answer as a web server does";
        length += (size_t)n;
        head = head_length(buffer, length);
    }
    size_t first = length - head;               /* of the file, and here already */
    char *start = malloc(first + 1);
    if (start == NULL) return strerror(ENOMEM);
    memcpy(start, buffer + head, first);
    buffer[head] = '\0';
    bool sized = content_length(buffer, &wanted);
    const char *wrong = NULL;
    if (sscanf(buffer, "HTTP/1.%*d %d", &status) != 1) {
        wrong = "the server does not answer as a web server does";
    } else if (status != 200) {
        snprintf(problem, sizeof(problem), status == 404 ? "the server does not have it" : "the server says: error %d", status);
        wrong = problem;
    }
    uint64_t got = first;
    if (wrong == NULL) wrong = put(out, start, first);
    free(start);
    while (wrong == NULL && (!sized || got < wanted)) {
        ssize_t n = stream_read(s, buffer, HEAD_MAX, QUIET_MS);
        if (n < 0) return n == STREAM_QUIET ? "the server stopped in the middle" : "the connection was broken";
        if (n == 0) break;
        got += (uint64_t)n;
        wrong = put(out, buffer, (size_t)n);
    }
    if (wrong == NULL && sized && got != wanted) wrong = "it did not arrive in full";
    return wrong;
}

static const char *get(const char *address, const char *file, struct sink *out) {
    static char why[200];
    char host[128], request[600];
    const char *path, *problem = NULL;
    bool secure;
    int port;
    if (!take_apart(address, &secure, host, sizeof(host), &port, &path)) return "its address is not https://HOST/PATH";
    size_t n = strlen(path);
    while (n > 0 && path[n - 1] == '/') n--;
    /* HTTP/1.0: the server closes at the end, and sends the file in one piece. */
    int length = snprintf(request, sizeof(request), "GET %.*s/%s HTTP/1.0\r\nHost: %s\r\nUser-Agent: inos\r\n\r\n",
                          (int)n, path, file, host);
    if (length >= (int)sizeof(request)) return strerror(ENAMETOOLONG);
    struct stream *s = stream_open(host, port, secure, NULL, why, sizeof(why), NULL);
    if (s == NULL) {
        size_t end = strlen(why);               /* it becomes part of a sentence */
        if (end > 0 && why[end - 1] == '.') why[end - 1] = '\0';
        return why;
    }
    if (!stream_write(s, request, (size_t)length)) problem = "the connection was broken";
    else problem = read_answer(s, out);
    stream_close(s);
    return problem;
}

const char *fetch(const char *place, const char *file, const char *to, uint64_t most) {
    char path[PATH_MAX];
    const char *problem;
    if (place[0] != '/' && strncmp(place, "http://", 7) != 0 && strncmp(place, "https://", 8) != 0) {
        return "its place is neither a folder nor https:// or http://";
    }
    struct sink out = { open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644), most };
    if (out.fd < 0) return strerror(errno);
    if (place[0] != '/') problem = get(place, file, &out);
    else if (snprintf(path, sizeof(path), "%s/%s", place, file) >= (int)sizeof(path)) problem = strerror(ENAMETOOLONG);
    else problem = copy_from(path, &out);
    if (close(out.fd) < 0 && problem == NULL) problem = strerror(errno);
    if (problem) unlink(to);
    return problem;
}
