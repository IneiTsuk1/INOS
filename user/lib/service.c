#include "libc.h"
#include "service.h"

int init_request(enum init_message_type type, const char *name, const char *text,
                 void (*line)(const char *text)) {
    struct init_message m = { .type = type };
    if (snprintf(m.name, sizeof(m.name), "%s", name) >= (int)sizeof(m.name) ||
        snprintf(m.text, sizeof(m.text), "%s", text) >= (int)sizeof(m.text)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int init = channel_connect_wait(INIT_CHANNEL);
    if (init < 0) return -1;
    int error = 0;
    if (channel_send(init, &m, sizeof(m), -1) < 0) error = errno;
    while (error == 0) {
        ssize_t n = channel_receive(init, &m, sizeof(m), NULL);
        if (n < 0 && errno == EINTR) continue;
        if (n != sizeof(m)) {
            error = n < 0 ? errno : EPIPE;      /* it ended */
        } else if (m.type == INIT_DONE) {
            error = m.error;
            m.text[sizeof(m.text) - 1] = '\0';
            if (line && m.text[0]) line(m.text);
            break;
        } else if (line) {
            m.text[sizeof(m.text) - 1] = '\0';
            line(m.text);
        }
    }
    close(init);
    errno = error;
    return error ? -1 : 0;
}

/* A pipe from init, so that nobody else can say it, and it cannot get lost
   among others that ask init for something. */
void service_ready(void) {
    const char *text = getenv(SERVICE_READY_FD);
    if (text == NULL) return;
    int fd = atoi(text);
    unsetenv(SERVICE_READY_FD);                 /* what we start is not the service */
    if (fd <= 2) return;
    while (write(fd, "", 1) < 0 && errno == EINTR) { }
    close(fd);
}
