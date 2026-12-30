/* get HOST PORT PATH [FILE], or get URL [FILE] (http:// or https://): fetch a
   web page over a TCP socket, from user mode (step 51). Prints the status line
   and the page, or saves the page in FILE. The kernel's "fetch" command does
   the same in the kernel. */
#include "libc.h"
#include "net.h"
#include "stream.h"

#define QUIET_MS 5000           /* a server that goes quiet: give up */

static char buffer[16384];          /* static: the stack is only 16 KiB */

static void say(const char *a, const char *b, const char *c) {
    print_error(a);
    print_error(b);
    print_error(c);
}

/* "https://HOST:PORT/PATH" into its parts. False if it is not one. */
static bool take_apart(char *url, bool *secure, char **host, uint64_t *port, char **path) {
    *secure = starts_with(url, "https://");
    if (!*secure && !starts_with(url, "http://")) return false;
    *host = url + (*secure ? 8 : 7);
    *port = *secure ? 443 : 80;
    char *end = *host + strcspn(*host, "/");
    static char rest[600];
    snprintf(rest, sizeof(rest), "%s", *end ? end : "/");
    *path = rest;
    *end = '\0';
    char *colon = strchr(*host, ':');
    if (colon) *colon = '\0';
    return **host && (!colon || parse_number(colon + 1, port));
}

int main(void) {
    char text[600];
    char *words[5];
    int count = 0;
    if (args(text, sizeof(text)) > 0) count = split_args(text, words, 5);
    uint64_t port = 0;
    bool secure = false, url = count > 0 && strstr(words[0], "://") != NULL;
    char *host = NULL, *path = NULL;
    const char *to_file = count == (url ? 2 : 4) ? words[count - 1] : NULL;
    bool good = url ? count <= 2 && take_apart(words[0], &secure, &host, &port, &path)
                    : (count == 3 || count == 4) && parse_number(words[1], &port);
    if (good && !url) {
        host = words[0];
        path = words[2];
    }
    if (!good || port == 0 || port > 65535 || path[0] != '/') {
        print_error("usage: get HOST PORT PATH [FILE]\n       get URL [FILE]\n");
        return 2;
    }
    uint64_t start = uptime();
    char problem[200];
    struct stream *s = stream_open(host, (int)port, secure, NULL, problem, sizeof(problem), NULL);
    if (s == NULL) {
        say("get: ", problem, "\n");
        return 1;
    }

    /* The request: HTTP/1.0, so the server closes when the page ends. */
    char request[700];
    request[0] = '\0';
    append(request, sizeof(request), "GET ");
    append(request, sizeof(request), path);
    append(request, sizeof(request), " HTTP/1.0\r\nHost: ");
    append(request, sizeof(request), host);
    append(request, sizeof(request), "\r\nUser-Agent: myos-get\r\n\r\n");
    if (!stream_write(s, request, text_length(request))) {
        say("get: could not send the request\n", "", "");
        stream_close(s);
        return 1;
    }

    /* Read the headers into `buffer`, up to the empty line after them. */
    uint64_t length = 0, body = 0;
    while (body == 0) {
        int64_t n = stream_read(s, buffer + length, sizeof(buffer) - 1 - length, QUIET_MS);
        if (n <= 0) break;
        length += (uint64_t)n;
        for (uint64_t i = 0; i + 3 < length; i++) {
            if (buffer[i] == '\r' && buffer[i + 1] == '\n' && buffer[i + 2] == '\r' &&
                buffer[i + 3] == '\n') {
                body = i + 4;
                break;
            }
        }
        if (length == sizeof(buffer) - 1) break;
    }
    if (body == 0) {
        say("get: that was not an HTTP answer\n", "", "");
        stream_close(s);
        return 1;
    }
    char status[128];               /* the first line: "HTTP/1.0 200 OK" */
    uint64_t line_end = 0;
    while (buffer[line_end] != '\r' && line_end < sizeof(status) - 1) {
        status[line_end] = buffer[line_end];
        line_end++;
    }
    status[line_end] = '\0';

    /* Then the page: what came with the headers, and the rest as it
       arrives, straight to the screen or the file. */
    int file = STDOUT;
    if (to_file) {
        file = open(to_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (file < 0) {
            say("get: cannot write ", to_file, "\n");
            stream_close(s);
            return 1;
        }
    } else {
        print(status);
        print("\n");
    }
    uint64_t saved = length - body;
    int64_t n = 0;
    if (write_file(file, buffer + body, saved) < 0) n = -1;
    while (n >= 0 && (n = stream_read(s, buffer, sizeof(buffer), QUIET_MS)) > 0) {
        if (write_file(file, buffer, (uint64_t)n) < 0) n = -1;
        saved += (uint64_t)n;
    }
    stream_close(s);
    if (n < 0) {
        say("get: the page did not arrive in full\n", "", "");
        if (file != STDOUT) close(file);
        return 1;
    }
    if (file != STDOUT) {
        close(file);
        uint64_t ms = uptime() - start;
        if (ms == 0) ms = 1;
        char number[21];
        print(status);
        print(": saved ");
        print(number_text(saved, number));
        print(" bytes to ");
        print(to_file);
        print(" in ");
        print(number_text(ms, number));
        print(" ms (");
        print(number_text(saved * 1000 / 1024 / ms, number));
        print(" KiB/s)\n");
    }
    return 0;
}
