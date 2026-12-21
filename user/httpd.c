/* httpd: the web server from step 49, now a user program (step 51).
   "start httpd" runs it in the background. It serves the files in /www
   on TCP port 80, one connection at a time, using only system calls:
   socket, bind, listen and accept for connections, read and write_file
   on them, and open and read for the files. */
#include "libc.h"
#include "net.h"

static char buffer[4096];           /* static: the stack is only 16 KiB */
static uint64_t requests;

static bool ends_with(const char *text, const char *end) {
    uint64_t a = text_length(text), b = text_length(end);
    return a >= b && same_text(text + a - b, end);
}

static const char *content_type(const char *path) {
    if (ends_with(path, ".html")) return "text/html; charset=utf-8";
    if (ends_with(path, ".css")) return "text/css";
    if (ends_with(path, ".txt")) return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

static void send_text(int c, const char *text) {
    write_file(c, text, text_length(text));
}

/* The status line and headers. There is no Content-Length: this server
   cannot ask how big a file is, and with HTTP/1.0 closing the connection
   marks the end of the body just as well. */
static void send_head(int c, const char *status, const char *type) {
    char head[256];
    head[0] = '\0';
    append(head, sizeof(head), "HTTP/1.0 ");
    append(head, sizeof(head), status);
    append(head, sizeof(head), "\r\nServer: myos httpd (user mode)\r\nContent-Type: ");
    append(head, sizeof(head), type);
    append(head, sizeof(head), "\r\nConnection: close\r\n\r\n");
    send_text(c, head);
}

static const char *send_error(int c, const char *status, const char *text) {
    send_head(c, status, "text/plain; charset=utf-8");
    send_text(c, text);
    return status;
}

/* GET /status: made fresh for each request. */
static const char *send_status(int c) {
    char page[512], number[21];
    uint64_t ms = uptime();
    page[0] = '\0';
    append(page, sizeof(page), "<!DOCTYPE html>\n<title>myos status</title>\n<h1>myos is up</h1>\n<ul>\n<li>Up for ");
    append(page, sizeof(page), number_text(ms / 1000, number));
    append(page, sizeof(page), " seconds</li>\n<li>");
    append(page, sizeof(page), number_text(requests, number));
    append(page, sizeof(page), " requests served</li>\n<li>Served by a user program, thread ");
    append(page, sizeof(page), number_text((uint64_t)getpid(), number));
    append(page, sizeof(page), "</li>\n</ul>\n");
    send_head(c, "200 OK", "text/html; charset=utf-8");
    send_text(c, page);
    return "200 OK";
}

/* GET /path: the file /www/path. A path ending in / means its index.html. */
static const char *send_file(int c, const char *path) {
    char full[160];
    if (text_length(path) > 140) return send_error(c, "414 URI Too Long", "That path is too long.\n");
    full[0] = '\0';
    append(full, sizeof(full), "/www");
    append(full, sizeof(full), path);
    if (ends_with(full, "/")) append(full, sizeof(full), "index.html");
    int file = open(full, O_RDONLY);
    if (file < 0) return send_error(c, "404 Not Found", "No such page.\n");
    send_head(c, "200 OK", content_type(full));
    int64_t n;
    while ((n = read(file, buffer, sizeof(buffer))) > 0) {
        if (write_file(c, buffer, (uint64_t)n) < 0) break;     /* they went away */
    }
    close(file);
    return "200 OK";
}

/* Read one request from connection `c` and answer it. Returns the status
   for the log, and puts the path in `path`. */
static const char *serve(int c, char *path, uint64_t path_size) {
    /* Read until the blank line that ends the request's headers. */
    uint64_t length = 0;
    bool complete = false;
    path[0] = '\0';
    while (!complete && length < sizeof(buffer) - 1) {
        int64_t n = read(c, buffer + length, sizeof(buffer) - 1 - length);
        if (n <= 0) break;          /* closed, or 5 s of silence (timeout) */
        length += (uint64_t)n;
        for (uint64_t i = 0; i + 3 < length; i++) {
            if (buffer[i] == '\r' && buffer[i + 1] == '\n' && buffer[i + 2] == '\r' &&
                buffer[i + 3] == '\n') {
                complete = true;
            }
        }
    }
    if (!complete) return send_error(c, "400 Bad Request", "That was not a request I understand.\n");
    buffer[length] = '\0';
    requests++;
    /* The first line is "METHOD /path HTTP/1.1". */
    if (!starts_with(buffer, "GET ")) return send_error(c, "501 Not Implemented", "Only GET works here.\n");
    char *start = buffer + 4, *end = start;
    while (*end != ' ' && *end != '\r' && *end != '\0') end++;
    *end = '\0';
    append(path, path_size, start);
    /* No ".." in paths: nobody gets out of /www. */
    for (char *p = start; *p != '\0'; p++) {
        if (p[0] == '.' && p[1] == '.') return send_error(c, "403 Forbidden", "No.\n");
    }
    if (start[0] != '/') return send_error(c, "400 Bad Request", "Paths start with /.\n");
    if (same_text(start, "/status")) return send_status(c);
    return send_file(c, start);
}

int main(void) {
    int server = socket(SOCKET_TCP);
    if (server < 0 || bind(server, 80) < 0 || listen(server) < 0) {
        print_error("httpd: cannot listen on port 80 (is another httpd running?)\n");
        return 1;
    }
    print("httpd: serving /www on port 80\n");
    for (;;) {
        struct net_address from;
        int c = accept(server, &from);
        if (c < 0) {                /* out of file numbers or memory: wait a bit */
            usleep(100 * 1000);
            continue;
        }
        timeout(c, 5000);           /* a client that goes quiet: give up on it */
        char path[64], ip[16];
        const char *status = serve(c, path, sizeof(path));
        close(c);
        /* One line per request, like a web server's access log. */
        print("httpd: ");
        print(ip_text(from.ip, ip));
        print(" GET ");
        print(path);
        print(" ");
        print(status);
        print("\n");
    }
}
