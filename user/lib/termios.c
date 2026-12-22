#include "termios.h"
#include "sys/syscall.h"
#include "errno.h"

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
