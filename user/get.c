/* get HOST PORT PATH [FILE]: fetch a web page over a TCP socket, from
   user mode (step 51). Prints the status line and the page, or saves the
   page in FILE. The kernel's "fetch" command does the same in the kernel. */
#include "libc.h"
#include "net.h"

static char buffer[16384];          /* static: the stack is only 16 KiB */

static void say(const char *a, const char *b, const char *c) {
    print_error(a);
    print_error(b);
    print_error(c);
}

int main(void) {
    char text[200];
    char *words[5];
    int count = 0;
    if (args(text, sizeof(text)) > 0) count = split_args(text, words, 5);
    uint64_t port;
    if (count < 3 || count > 4 || !parse_number(words[1], &port) || port == 0 ||
        port > 65535 || words[2][0] != '/') {
        print_error("usage: get HOST PORT PATH [FILE]\n");
        return 2;
    }
    struct net_address to;
    const char *error = resolve_address(words[0], &to);
    if (error != 0) {
        say("get: ", words[0], ": ");
        say(error, "\n", "");
        return 1;
    }
    to.port = (uint16_t)port;
    uint64_t start = uptime();
    int s = socket(SOCKET_TCP);
    if (s < 0 || connect(s, &to) < 0) {
        say("get: could not connect to ", words[0], "\n");
        return 1;
    }
    timeout(s, 5000);               /* a server that goes quiet: give up */

    /* The request: HTTP/1.0, so the server closes when the page ends. */
    char request[256];
    request[0] = '\0';
    append(request, sizeof(request), "GET ");
    append(request, sizeof(request), words[2]);
    append(request, sizeof(request), " HTTP/1.0\r\nHost: ");
    append(request, sizeof(request), words[0]);
    append(request, sizeof(request), "\r\nUser-Agent: myos-get\r\n\r\n");
    if (write_file(s, request, text_length(request)) < 0) {
        say("get: could not send the request\n", "", "");
        close(s);
        return 1;
    }

    /* Read the headers into `buffer`, up to the empty line after them. */
    uint64_t length = 0, body = 0;
    while (body == 0) {
        int64_t n = read(s, buffer + length, sizeof(buffer) - 1 - length);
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
        close(s);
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
    if (count == 4) {
        file = open(words[3], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (file < 0) {
            say("get: cannot write ", words[3], "\n");
            close(s);
            return 1;
        }
    } else {
        print(status);
        print("\n");
    }
    uint64_t saved = length - body;
    int64_t n = 0;
    if (write_file(file, buffer + body, saved) < 0) n = -1;
    while (n >= 0 && (n = read(s, buffer, sizeof(buffer))) > 0) {
        if (write_file(file, buffer, (uint64_t)n) < 0) n = -1;
        saved += (uint64_t)n;
    }
    close(s);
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
        print(words[3]);
        print(" in ");
        print(number_text(ms, number));
        print(" ms (");
        print(number_text(saved * 1000 / 1024 / ms, number));
        print(" KiB/s)\n");
    }
    return 0;
}
