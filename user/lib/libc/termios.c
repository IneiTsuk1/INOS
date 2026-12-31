#include "termios.h"
#include "sys/syscall.h"
#include "sys/ioctl.h"
#include "pty.h"
#include "errno.h"
#include <stdarg.h>
#include <stddef.h>

int tcgetattr(int fd, struct termios *out) {
    return (int)__syscall_ret(__syscall3(SYS_IOCTL, fd, TCGETS, (long)out));
}

int tcsetattr(int fd, int when, const struct termios *settings) {
    static const unsigned long requests[] = { TCSETS, TCSETSW, TCSETSF };
    if (when < 0 || when > 2) {
        errno = EINVAL;
        return -1;
    }
    return (int)__syscall_ret(__syscall3(SYS_IOCTL, fd, (long)requests[when], (long)settings));
}

int ioctl(int fd, unsigned long request, ...) {
    va_list list;
    va_start(list, request);
    void *arg = va_arg(list, void *);
    va_end(list);
    return (int)__syscall_ret(__syscall3(SYS_IOCTL, fd, (long)request, (long)arg));
}

int openpty(int *master, int *slave, char *name, const struct termios *settings,
            const struct winsize *size) {
    int fds[2];
    if (name) name[0] = '\0';                   /* ours have no name */
    if (__syscall_ret(__syscall1(SYS_OPENPTY, fds)) < 0) return -1;
    if (settings) tcsetattr(fds[1], TCSANOW, settings);
    if (size) ioctl(fds[1], TIOCSWINSZ, size);
    *master = fds[0];
    *slave = fds[1];
    return 0;
}
