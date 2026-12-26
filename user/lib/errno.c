/* errno, and the way every wrapper turns the kernel's -errno into it. */
#include <stdarg.h>
#include "libc.h"
#include "sys/syscall.h"


long __syscall_ret(long result) {
    if (result < 0 && result >= -ERRNO_MAX) {
        errno = (int)-result;
        return -1;
    }
    return result;
}

long syscall(long number, ...) {
    va_list list;
    va_start(list, number);
    long a[6];
    for (int i = 0; i < 6; i++) a[i] = va_arg(list, long);
    va_end(list);
    return __syscall_ret(__syscall6(number, a[0], a[1], a[2], a[3], a[4], a[5]));
}

static const struct { int number; const char *text; } messages[] = {
    { EMSGSIZE, "Message too long" },
    { EPERM, "Operation not permitted" }, { ENOENT, "No such file or directory" },
    { ESRCH, "No such process" }, { EINTR, "Interrupted system call" },
    { EIO, "Input/output error" }, { E2BIG, "Argument list too long" },
    { ENOEXEC, "Exec format error" }, { EBADF, "Bad file descriptor" },
    { ECHILD, "No child processes" }, { EAGAIN, "Resource temporarily unavailable" },
    { ENOMEM, "Cannot allocate memory" }, { EACCES, "Permission denied" },
    { EFAULT, "Bad address" }, { EBUSY, "Device or resource busy" },
    { EEXIST, "File exists" }, { EXDEV, "Invalid cross-device link" },
    { ENOTDIR, "Not a directory" }, { EISDIR, "Is a directory" },
    { EINVAL, "Invalid argument" }, { EMFILE, "Too many open files" },
    { ENOTTY, "Not a terminal" }, { EFBIG, "File too large" },
    { ENOSPC, "No space left on device" }, { ESPIPE, "Illegal seek" },
    { EROFS, "Read-only file system" }, { EPIPE, "Broken pipe" },
    { ERANGE, "Result too large" }, { ENAMETOOLONG, "File name too long" },
    { ENOSYS, "Function not implemented" }, { ENOTEMPTY, "Directory not empty" },
    { ELOOP, "Too many levels of symbolic links" }, { ENOTSOCK, "Not a socket" },
    { EOPNOTSUPP, "Operation not supported" }, { EADDRINUSE, "Address already in use" },
    { ENOTCONN, "Not connected" }, { ETIMEDOUT, "Connection timed out" },
    { ECONNREFUSED, "Connection refused" },
    { EDESTADDRREQ, "Destination address required" },
    { ENOPROTOOPT, "Protocol not available" },
    { EAFNOSUPPORT, "Address family not supported" },
    { ENETUNREACH, "Network is unreachable" },
    { ECONNRESET, "Connection reset by peer" },
    { EISCONN, "Already connected" },
    { EHOSTUNREACH, "No route to host" },
    { EALREADY, "Connection already in progress" },
    { EINPROGRESS, "Connection in progress" },
    { EOVERFLOW, "Value too large" },
    { EKEYREJECTED, "Key was rejected by service" },
    { EPROTOTYPE, "Protocol wrong type for socket" },
    { EPROTONOSUPPORT, "Protocol not supported" },
};

char *strerror(int error) {
    for (size_t i = 0; i < sizeof(messages) / sizeof(messages[0]); i++) {
        if (messages[i].number == error) return (char *)messages[i].text;
    }
    return "Unknown error";
}

void perror(const char *prefix) {
    if (prefix && *prefix) dprintf(STDERR_FILENO, "%s: %s\n", prefix, strerror(errno));
    else dprintf(STDERR_FILENO, "%s\n", strerror(errno));
}
