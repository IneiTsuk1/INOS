/* The POSIX wrappers for files, ids, time and memory: each passes its
   arguments to the kernel and turns -errno into -1 and errno. */
#include <stdarg.h>
#include "libc.h"
#include "sys/syscall.h"
#include "sched.h"
#include "poll.h"
#include "sys/ioctl.h"

#define CALL0(n)          __syscall_ret(__syscall0(n))
#define CALL1(n, a)       __syscall_ret(__syscall1(n, a))
#define CALL2(n, a, b)    __syscall_ret(__syscall2(n, a, b))
#define CALL3(n, a, b, c) __syscall_ret(__syscall3(n, (long)(a), (long)(b), (long)(c)))

/* ---- Files ---- */
ssize_t read(int fd, void *buffer, size_t count) { return CALL3(SYS_READ, fd, buffer, count); }
ssize_t write(int fd, const void *data, size_t count) { return CALL3(SYS_WRITE, fd, data, count); }
ssize_t write_file(int fd, const void *data, size_t count) { return write(fd, data, count); }
int close(int fd) { return (int)CALL1(SYS_CLOSE, fd); }
off_t lseek(int fd, off_t offset, int whence) { return CALL3(SYS_LSEEK, fd, offset, whence); }
int poll(struct pollfd *fds, nfds_t count, int timeout) {
    return (int)CALL3(SYS_POLL, fds, count, timeout);
}
int dup(int fd) { return (int)CALL1(SYS_DUP, fd); }
int dup2(int fd, int to) { return (int)CALL2(SYS_DUP2, fd, to); }
int pipe(int fds[2]) { return (int)CALL1(SYS_PIPE, fds); }
int pipe2(int fds[2], int flags) { return (int)CALL2(SYS_PIPE2, fds, flags); }
int access(const char *path, int mode) { return (int)CALL2(SYS_ACCESS, path, mode); }
int unlink(const char *path) { return (int)CALL1(SYS_UNLINK, path); }
int rmdir(const char *path) { return (int)CALL1(SYS_RMDIR, path); }
int link(const char *existing, const char *path) { return (int)CALL2(SYS_LINK, existing, path); }
int symlink(const char *target, const char *path) { return (int)CALL2(SYS_SYMLINK, target, path); }
ssize_t readlink(const char *path, char *buffer, size_t size) {
    return CALL3(SYS_READLINK, path, buffer, size);
}
int rename(const char *from, const char *to) { return (int)CALL2(SYS_RENAME, from, to); }
int chdir(const char *path) { return (int)CALL1(SYS_CHDIR, path); }
char *getcwd(char *buffer, size_t size) {
    return CALL2(SYS_GETCWD, buffer, size) < 0 ? NULL : buffer;
}
int ftruncate(int fd, off_t length) { return (int)CALL2(SYS_FTRUNCATE, fd, length); }
void sync(void) { __syscall0(SYS_SYNC); }

int isatty(int fd) {
    struct stat st;
    if (fstat(fd, &st) < 0) return 0;
    if (!S_ISCHR(st.st_mode)) {
        errno = ENOTTY;
        return 0;
    }
    return 1;
}

int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list list;
        va_start(list, flags);
        mode = va_arg(list, mode_t);
        va_end(list);
    }
    return (int)CALL3(SYS_OPEN, path, flags, mode);
}

int creat(const char *path, mode_t mode) {
    return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int fcntl(int fd, int command, ...) {
    va_list list;
    va_start(list, command);
    long arg = va_arg(list, long);
    va_end(list);
    return (int)CALL3(SYS_FCNTL, fd, command, arg);
}

int stat(const char *path, struct stat *out) { return (int)CALL2(SYS_STAT, path, out); }
int lstat(const char *path, struct stat *out) { return (int)CALL2(SYS_LSTAT, path, out); }
int fstat(int fd, struct stat *out) { return (int)CALL2(SYS_FSTAT, fd, out); }
int mkdir(const char *path, mode_t mode) { return (int)CALL2(SYS_MKDIR, path, mode); }
mode_t umask(mode_t mask) { return (mode_t)__syscall1(SYS_UMASK, mask); }
int chmod(const char *path, mode_t mode) { return (int)CALL2(SYS_CHMOD, path, mode); }
int fchmod(int fd, mode_t mode) { return (int)CALL2(SYS_FCHMOD, fd, mode); }
int chown(const char *path, uid_t owner, gid_t group) { return (int)CALL3(SYS_CHOWN, path, (int32_t)owner, (int32_t)group); }
int fchown(int fd, uid_t owner, gid_t group) { return (int)CALL3(SYS_FCHOWN, fd, (int32_t)owner, (int32_t)group); }

/* ---- Ids ---- */
/* The process id never changes, so it is asked for once and kept (as
   glibc once did). fork's child forgets it (process.c). */
pid_t __libc_pid;
pid_t getpid(void) {
    if (__libc_pid == 0) __libc_pid = (pid_t)__syscall0(SYS_GETPID);
    return __libc_pid;
}
pid_t getppid(void) { return (pid_t)__syscall0(SYS_GETPPID); }
pid_t setsid(void) { return (pid_t)CALL0(SYS_SETSID); }
pid_t getsid(pid_t pid) { return (pid_t)CALL1(SYS_GETSID, pid); }
int setpgid(pid_t pid, pid_t pgid) { return (int)CALL2(SYS_SETPGID, pid, pgid); }
pid_t getpgid(pid_t pid) { return (pid_t)CALL1(SYS_GETPGID, pid); }
pid_t getpgrp(void) { return getpgid(0); }

pid_t tcgetpgrp(int fd) {
    pid_t group;
    return ioctl(fd, TIOCGPGRP, &group) < 0 ? -1 : group;
}

int tcsetpgrp(int fd, pid_t pgid) {
    return ioctl(fd, TIOCSPGRP, &pgid);
}
uid_t getuid(void) { return (uid_t)__syscall0(SYS_GETUID); }
uid_t geteuid(void) { return (uid_t)__syscall0(SYS_GETEUID); }
gid_t getgid(void) { return (gid_t)__syscall0(SYS_GETGID); }
gid_t getegid(void) { return (gid_t)__syscall0(SYS_GETEGID); }
int setuid(uid_t uid) { return (int)CALL1(SYS_SETUID, uid); }
int seteuid(uid_t uid) { return (int)CALL1(SYS_SETEUID, uid); }
int setgid(gid_t gid) { return (int)CALL1(SYS_SETGID, gid); }
int setegid(gid_t gid) { return (int)CALL1(SYS_SETEGID, gid); }

int getrlimit(int resource, struct rlimit *out) { return (int)CALL2(SYS_GETRLIMIT, resource, out); }
int setrlimit(int resource, const struct rlimit *limit) {
    return (int)CALL2(SYS_SETRLIMIT, resource, limit);
}

int getpriority(int which, int who) {
    long r = CALL2(SYS_GETPRIORITY, which, who);
    return r < 0 ? -1 : 20 - (int)r;            /* the kernel adds 20, as Linux */
}

int setpriority(int which, int who, int value) {
    return (int)CALL3(SYS_SETPRIORITY, which, who, value);
}

int sched_yield(void) { return (int)CALL0(SYS_SCHED_YIELD); }

int sched_setaffinity(int pid, size_t size, const cpu_set_t *set) {
    return (int)CALL3(SYS_SCHED_SETAFFINITY, pid, size, set);
}

int sched_getaffinity(int pid, size_t size, cpu_set_t *set) {
    long r = CALL3(SYS_SCHED_GETAFFINITY, pid, size, set);
    return r < 0 ? -1 : 0;                      /* the kernel gives the size, as Linux */
}

int sched_setattr(int id, const struct sched_attr *attr) { return (int)CALL2(SYS_SCHED_SETATTR, id, attr); }
int sched_getattr(int id, struct sched_attr *attr) { return (int)CALL2(SYS_SCHED_GETATTR, id, attr); }
int cpu_limit(int pid, int percent) { return (int)CALL2(SYS_CPU_LIMIT, pid, (long)percent); }

int sched_getcpu(void) {
    unsigned cpu;
    return CALL3(SYS_GETCPU, &cpu, 0, 0) < 0 ? -1 : (int)cpu;
}

/* ---- Time ---- */
/* CLOCK_MONOTONIC and CLOCK_REALTIME from the time page, without a
   system call (struct inos_vdata in inos/abi.h). False: make the call. */
static bool clock_from_page(clockid_t clock, int64_t *ns) {
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) return false;
    const volatile struct inos_vdata *v = (const volatile struct inos_vdata *)INOS_VDATA_ADDRESS;
    if (v->magic != INOS_VDATA_MAGIC) return false;
    uint64_t rate = v->tsc_per_ms;
    if (rate == 0) return false;
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    uint64_t tsc = ((uint64_t)high << 32) | low;
    *ns = (int64_t)(tsc / rate * 1000000ull + tsc % rate * 1000000ull / rate);
    if (clock == CLOCK_REALTIME) *ns += v->realtime_offset_ns;
    return true;
}

int clock_gettime(clockid_t clock, struct timespec *out) {
    int64_t ns;
    if (out != NULL && clock_from_page(clock, &ns)) {
        out->tv_sec = ns / 1000000000ll;
        out->tv_nsec = ns % 1000000000ll;
        return 0;
    }
    return (int)CALL2(SYS_CLOCK_GETTIME, clock, out);
}
int clock_getres(clockid_t clock, struct timespec *out) {
    return (int)CALL2(SYS_CLOCK_GETRES, clock, out);
}
int nanosleep(const struct timespec *request, struct timespec *left) {
    return (int)CALL2(SYS_NANOSLEEP, request, left);
}
int clock_nanosleep(clockid_t clock, int flags, const struct timespec *request,
                    struct timespec *left) {
    /* POSIX: this one returns the error number itself, not -1. */
    long r = __syscall4(SYS_CLOCK_NANOSLEEP, clock, flags, (long)request, (long)left);
    return r < 0 ? (int)-r : 0;
}
int gettimeofday(struct timeval *out, struct timezone *zone) {
    if (zone) zone->tz_minuteswest = zone->tz_dsttime = 0;
    int64_t ns;
    if (out != NULL && clock_from_page(CLOCK_REALTIME, &ns)) {
        out->tv_sec = ns / 1000000000ll;
        out->tv_usec = (ns % 1000000000ll) / 1000;
        return 0;
    }
    return (int)CALL2(SYS_GETTIMEOFDAY, out, 0);
}
time_t time(time_t *out) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) < 0) return -1;
    if (out) *out = ts.tv_sec;
    return ts.tv_sec;
}

unsigned sleep(unsigned seconds) {
    struct timespec ts = { seconds, 0 }, left = ts;
    if (nanosleep(&ts, &left) == 0) return 0;
    return (unsigned)left.tv_sec + (left.tv_nsec >= 500000000);     /* what a signal cut off */
}

int usleep(uint64_t microseconds) {
    struct timespec ts = { (int64_t)(microseconds / 1000000), (int64_t)(microseconds % 1000000) * 1000 };
    return nanosleep(&ts, NULL);
}

unsigned alarm(unsigned seconds) { return (unsigned)__syscall1(SYS_ALARM, seconds); }
int pause(void) { return (int)CALL0(SYS_PAUSE); }

int uname(struct utsname *out) { return (int)CALL1(SYS_UNAME, out); }
int sysinfo(struct sysinfo *out) { return (int)CALL1(SYS_SYSINFO, out); }
ssize_t getrandom(void *buffer, size_t length, unsigned flags) {
    return CALL3(SYS_GETRANDOM, buffer, length, flags);
}
int statvfs(const char *path, struct statvfs *out) { return (int)CALL2(SYS_STATVFS, path, out); }
int reboot(int command) { return (int)CALL1(SYS_REBOOT, (long)(unsigned)command); }

/* ---- Memory ---- */
void *mmap(void *address, size_t length, int prot, int flags, int fd, off_t offset) {
    long r = __syscall6(SYS_MMAP, (long)address, (long)length, prot, flags, fd, offset);
    if (r < 0 && r >= -ERRNO_MAX) {
        errno = (int)-r;
        return MAP_FAILED;
    }
    return (void *)r;
}
int munmap(void *address, size_t length) { return (int)CALL2(SYS_MUNMAP, address, length); }
int shm_open(const char *name, int flags, mode_t mode) { return (int)CALL3(SYS_SHM_OPEN, name, flags, mode); }
int shm_unlink(const char *name) { return (int)CALL1(SYS_SHM_UNLINK, name); }
int mprotect(void *address, size_t length, int prot) {
    return (int)CALL3(SYS_MPROTECT, address, length, prot);
}
int mlock(const void *address, size_t length) { return (int)CALL2(SYS_MLOCK, address, length); }
int munlock(const void *address, size_t length) { return (int)CALL2(SYS_MUNLOCK, address, length); }
int msync(void *address, size_t length, int flags) {
    return (int)CALL3(SYS_MSYNC, address, length, flags);
}
int madvise(void *address, size_t length, int advice) {
    return (int)CALL3(SYS_MADVISE, address, length, advice);
}

/* brk and sbrk: the kernel's brk always answers with where the end is now. */
static uintptr_t current_break;

int brk(void *end) {
    uintptr_t now = (uintptr_t)__syscall1(SYS_BRK, end);
    current_break = now;
    if (now != (uintptr_t)end) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

void *sbrk(intptr_t increment) {
    if (current_break == 0) current_break = (uintptr_t)__syscall1(SYS_BRK, 0);
    uintptr_t old = current_break;
    if (increment == 0) return (void *)old;
    if (brk((void *)(old + increment)) < 0) return (void *)-1;
    return (void *)old;
}

int getpagesize(void) { return 4096; }
