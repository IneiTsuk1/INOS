/* calltest [NAME ...]: what a program may pass to a system call, and what the
   kernel must make of it (docs/syscall-audit.md). Run as root; what needs a
   user without rights is done by children that become nobody. Each group of
   checks runs in a child of its own, so one that takes the kernel's side
   down shows as a failed group. `calltest stdin SIZE < FILE` is apart: several
   threads read standard input, and must get SIZE bytes in all. */
#include "libc.h"
#include "pthread.h"
#include "sys/mman.h"
#include "sys/ptrace.h"
#include "sys/syscall.h"
#include "sys/wait.h"

#define PAGE 4096
#define NOBODY 65534

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

static long call(long n, long a, long b, long c, long d, long e, long f) {
    return __syscall6(n, a, b, c, d, e, f);
}
#define CALL(n, a, b, c, d, e) call(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)

/* A page to use, with nothing mapped after it. */
static uint8_t *lone_page(int prot) {
    uint8_t *p = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    memset(p, 0, PAGE);
    munmap(p + PAGE, PAGE);
    if (prot != (PROT_READ | PROT_WRITE)) mprotect(p, PAGE, prot);
    return p;
}

static long free_kb(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    long total = 0, value;
    if (f == NULL) return -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemFree: %ld", &value) == 1 || sscanf(line, "PageCaches: %ld", &value) == 1) total += value;
    }
    fclose(f);
    return total;
}

/* ---- Pointers ---------------------------------------------------------------- */

#define IN  1                       /* the kernel reads there */
#define OUT 2                       /* it writes there        */
#define SIZED 4                     /* the structure begins with its size */

/* Every call that takes a pointer: `at` is the argument it is, `size` what the
   kernel moves there. The others are such that only the pointer is wrong. */
enum { RW_FILE = -100, A_PIPE_IN, A_PIPE_OUT, A_DIR, A_UDP, A_TCP, A_UNIX, A_EVENT, A_CHANNEL, A_SERVER, A_AUDIO_OUT, A_AUDIO_IN, A_DEVICES, A_PTY, A_WATCHED, A_PATH, A_BUFFER };

static const struct pointer {
    short nr;
    const char *name;
    int at, way;
    size_t size;
    long args[5];
} pointers[] = {
    { SYS_READ, "read", 1, OUT, 64, { RW_FILE, 0, 64 } },
    { SYS_WRITE, "write", 1, IN, 64, { RW_FILE, 0, 64 } },
    { SYS_WRITE, "write to a pipe", 1, IN, 64, { A_PIPE_OUT, 0, 64 } },
    { SYS_WRITE, "write to a terminal", 1, IN, 64, { A_PTY, 0, 64 } },
    { SYS_WRITE, "write to an eventfd", 1, IN, 8, { A_EVENT, 0, 8 } },
    { SYS_OPEN, "open", 0, IN, 0, { 0 } },
    { SYS_STAT, "stat's path", 0, IN, 0, { 0, A_BUFFER } },
    { SYS_STAT, "stat", 1, OUT, sizeof(struct stat), { A_PATH, 0 } },
    { SYS_LSTAT, "lstat", 1, OUT, sizeof(struct stat), { A_PATH, 0 } },
    { SYS_FSTAT, "fstat", 1, OUT, sizeof(struct stat), { RW_FILE, 0 } },
    { SYS_ACCESS, "access", 0, IN, 0, { 0 } },
    { SYS_PIPE, "pipe", 0, OUT, 8, { 0 } },
    { SYS_PIPE2, "pipe2", 0, OUT, 8, { 0, O_CLOEXEC } },
    { SYS_OPENPTY, "openpty", 0, OUT, 8, { 0 } },
    { SYS_GETDENTS, "getdents", 1, OUT, 512, { A_DIR, 0, 512 } },
    { SYS_MKDIR, "mkdir", 0, IN, 0, { 0, 0755 } },
    { SYS_RMDIR, "rmdir", 0, IN, 0, { 0 } },
    { SYS_UNLINK, "unlink", 0, IN, 0, { 0 } },
    { SYS_RENAME, "rename from", 0, IN, 0, { 0, A_PATH } },
    { SYS_RENAME, "rename to", 1, IN, 0, { A_PATH, 0 } },
    { SYS_LINK, "link", 1, IN, 0, { A_PATH, 0 } },
    { SYS_SYMLINK, "symlink's text", 0, IN, 0, { 0, A_PATH } },
    { SYS_SYMLINK, "symlink", 1, IN, 0, { A_PATH, 0 } },
    { SYS_READLINK, "readlink's path", 0, IN, 0, { 0, A_BUFFER, 64 } },
    { SYS_CHDIR, "chdir", 0, IN, 0, { 0 } },
    { SYS_GETCWD, "getcwd", 0, OUT, 2, { 0, 128 } },
    { SYS_CHMOD, "chmod", 0, IN, 0, { 0, 0644 } },
    { SYS_CHOWN, "chown", 0, IN, 0, { 0, -1, -1 } },
    { SYS_POLL, "poll", 0, IN | OUT, 16, { 0, 2, 0 } },
    { SYS_IOCTL, "ioctl TCGETS", 2, OUT, sizeof(struct termios), { A_PTY, TCGETS, 0 } },
    { SYS_IOCTL, "ioctl TCSETS", 2, IN, sizeof(struct termios), { A_PTY, TCSETS, 0 } },
    { SYS_IOCTL, "ioctl TIOCGWINSZ", 2, OUT, sizeof(struct winsize), { A_PTY, TIOCGWINSZ, 0 } },
    { SYS_IOCTL, "ioctl TIOCSWINSZ", 2, IN, sizeof(struct winsize), { A_PTY, TIOCSWINSZ, 0 } },
    { SYS_STATVFS, "statvfs", 1, OUT, 56, { A_PATH, 0 } },
    { SYS_MOUNT, "mount's source", 0, IN, 0, { 0, A_PATH, 0 } },
    { SYS_MOUNT_FLAGS, "mount_flags's source", 0, IN, 0, { 0, A_PATH, 0, 0 } },
    { SYS_DISK_READ, "disk_read's name", 0, IN, 0, { 0, 0, 1, A_BUFFER } },
    { SYS_DISK_WRITE, "disk_write's name", 0, IN, 0, { 0, 0, 1, A_BUFFER } },
    { SYS_DISK_WRITE, "disk_write", 3, IN, 512, { A_PATH, 0, 1, 0 } },
    { SYS_DISK_CRYPT, "disk_crypt", 0, IN | SIZED, sizeof(struct disk_crypt), { 0 } },
    { SYS_UMOUNT, "umount", 0, IN, 0, { 0 } },
    { SYS_MODULE_LOAD, "module_load", 0, IN, 0, { 0 } },
    { SYS_MODULE_UNLOAD, "module_unload", 0, IN, 0, { 0 } },
    { SYS_EXECVE, "execve", 0, IN, 0, { 0, 0, 0 } },
    { SYS_EXECVE, "execve's argv", 1, IN, 8, { A_PATH, 0, 0 } },
    { SYS_EXECVE, "execve's envp", 2, IN, 8, { A_PATH, 0, 0 } },
    { SYS_WAITPID, "waitpid", 1, OUT, 4, { -1, 0, WNOHANG } },
    { SYS_NANOSLEEP, "nanosleep", 0, IN, 16, { 0, 0 } },
    { SYS_GETRLIMIT, "getrlimit", 1, OUT, 16, { RLIMIT_NOFILE, 0 } },
    { SYS_SETRLIMIT, "setrlimit", 1, IN, 16, { RLIMIT_CORE, 0 } },
    { SYS_SCHED_SETAFFINITY, "sched_setaffinity", 2, IN, 8, { 0, 8, 0 } },
    { SYS_SCHED_GETAFFINITY, "sched_getaffinity", 2, OUT, 8, { 0, 8, 0 } },
    { SYS_SCHED_SETATTR, "sched_setattr", 1, IN | SIZED, sizeof(struct sched_attr), { 0, 0 } },
    { SYS_SCHED_GETATTR, "sched_getattr", 1, OUT | SIZED, sizeof(struct sched_attr), { 0, 0 } },
    { SYS_GETCPU, "getcpu", 0, OUT, 4, { 0, 0 } },
    { SYS_SPAWN, "spawn", 0, IN, sizeof(struct spawn_request), { 0 } },
    { SYS_FUTEX, "futex", 0, IN, 4, { 0, FUTEX_WAIT, 12345, 0 } },
    { SYS_FUTEX, "futex's time limit", 3, IN, 16, { A_BUFFER, FUTEX_WAIT, 0, 0 } },
    { SYS_VMSTAT, "vmstat", 0, OUT, sizeof(struct vm_stats), { 0 } },
    { SYS_SIGACTION, "sigaction", 1, IN, 32, { SIGUSR1, 0, 0 } },
    { SYS_SIGACTION, "sigaction's old", 2, OUT, 32, { SIGUSR1, 0, 0 } },
    { SYS_SIGPROCMASK, "sigprocmask", 1, IN, 8, { SIG_BLOCK, 0, 0 } },
    { SYS_SIGPROCMASK, "sigprocmask's old", 2, OUT, 8, { SIG_BLOCK, 0, 0 } },
    { SYS_SIGPENDING, "sigpending", 0, OUT, 8, { 0 } },
    { SYS_SIGSUSPEND, "sigsuspend", 0, IN, 8, { 0 } },
    { SYS_SIGALTSTACK, "sigaltstack", 0, IN, 24, { 0, 0 } },
    { SYS_SIGALTSTACK, "sigaltstack's old", 1, OUT, 24, { 0, 0 } },
    { SYS_UNAME, "uname", 0, OUT, 325, { 0 } },
    { SYS_GETTIMEOFDAY, "gettimeofday", 0, OUT, 16, { 0 } },
    { SYS_CLOCK_GETTIME, "clock_gettime", 1, OUT, 16, { 0, 0 } },
    { SYS_CLOCK_GETRES, "clock_getres", 1, OUT, 16, { 0, 0 } },
    { SYS_CLOCK_NANOSLEEP, "clock_nanosleep", 2, IN, 16, { 0, 0, 0, 0 } },
    { SYS_SYSINFO, "sysinfo", 0, OUT, sizeof(struct sysinfo), { 0 } },
    { SYS_GETRANDOM, "getrandom", 0, OUT, 64, { 0, 64, 0 } },
    { SYS_CONNECT, "connect", 1, IN, sizeof(struct net_address), { A_TCP, 0 } },
    { SYS_SENDTO, "sendto", 1, IN, 64, { A_UDP, 0, 64, 0 } },
    { SYS_SENDTO, "sendto's address", 3, IN, sizeof(struct net_address), { A_UDP, A_BUFFER, 8, 0 } },
    { SYS_RECVFROM, "recvfrom", 1, OUT, 64, { A_UDP, 0, 64, 0 } },
    { SYS_SETSOCKOPT, "setsockopt", 3, IN, 4, { A_UDP, SOL_SOCKET, SO_BROADCAST, 0, 4 } },
    { SYS_GETSOCKOPT, "getsockopt's size", 4, IN, 4, { A_UDP, SOL_SOCKET, SO_BROADCAST, A_BUFFER, 0 } },
    { SYS_GETSOCKNAME, "getsockname", 1, OUT, sizeof(struct net_address), { A_UDP, 0 } },
    { SYS_PING_ADDRESS, "ping_address", 0, IN, sizeof(struct net_address), { 0, 100, 0 } },
    { SYS_NET_CONFIGURE, "net_configure", 0, IN, sizeof(struct net_setup), { 0 } },
    { SYS_SHM_OPEN, "shm_open", 0, IN, 0, { 0, O_RDWR } },
    { SYS_SHM_UNLINK, "shm_unlink", 0, IN, 0, { 0 } },
    { SYS_CHANNEL_LISTEN, "channel_listen", 0, IN, 0, { 0 } },
    { SYS_CHANNEL_CONNECT, "channel_connect", 0, IN, 0, { 0 } },
    { SYS_CHANNEL_SEND, "channel_send", 1, IN, 64, { A_CHANNEL, 0, 64, -1 } },
    { SYS_CHANNEL_RECEIVE, "channel_receive", 1, OUT, 64, { A_CHANNEL, 0, 64, 0 } },
    { SYS_CHANNEL_PEER, "channel_peer", 1, OUT, 16, { A_CHANNEL, 0 } },
    { SYS_CHANNEL_APP, "channel_app", 1, OUT, 1, { A_SERVER, 0, 128 } },
    { SYS_AUDIO_OPEN, "audio_open", 0, IN | SIZED, sizeof(struct audio_format), { 0 } },
    { SYS_WRITE, "write to a stream of sound", 1, IN, 64, { A_AUDIO_OUT, 0, 64 } },
    { SYS_READ, "read from a stream of sound", 1, OUT, 64, { A_AUDIO_IN, 0, 64 } },
    { SYS_READ, "read which devices changed", 1, OUT, 8, { A_DEVICES, 0, 8 } },
    { SYS_SOCKETPAIR, "socketpair", 1, OUT, 8, { SOCK_STREAM, 0 } },
    { SYS_UNIX_BIND, "unix_bind", 1, IN, 0, { A_UNIX, 0 } },
    { SYS_UNIX_CONNECT, "unix_connect", 1, IN, 0, { A_UNIX, 0 } },
    { SYS_UNIX_SEND, "unix_send", 1, IN, 64, { A_UNIX, 0, 64, 0, -1 } },
    { SYS_UNIX_RECEIVE, "unix_receive", 1, OUT, 64, { A_UNIX, 0, 64, MSG_DONTWAIT, 0 } },
    { SYS_UNIX_PEER, "unix_peer", 1, OUT, 16, { A_UNIX, 0 } },
    { SYS_SYSCALL_STATS, "syscall_stats", 0, OUT, 256 * 24, { 0, 256 } },
    { SYS_PTRACE, "ptrace GETREGS", 3, OUT | SIZED, sizeof(struct ptrace_regs), { PTRACE_GETREGS, A_WATCHED, 0, 0 } },
    { SYS_PTRACE, "ptrace SETREGS", 3, IN | SIZED, sizeof(struct ptrace_regs), { PTRACE_SETREGS, A_WATCHED, 0, 0 } },
    { SYS_PTRACE, "ptrace EVENT", 3, OUT | SIZED, sizeof(struct ptrace_event), { PTRACE_EVENT, A_WATCHED, 0, 0 } },
    { SYS_PTRACE, "ptrace MAP", 3, OUT | SIZED, sizeof(struct ptrace_map), { PTRACE_MAP, A_WATCHED, 0, 0 } },
    { SYS_PTRACE, "ptrace READ", 3, OUT, 64, { PTRACE_READ, A_WATCHED, A_BUFFER, 0, 64 } },
    { SYS_PTRACE, "ptrace WRITE", 3, IN, 64, { PTRACE_WRITE, A_WATCHED, A_BUFFER, 0, 64 } },
    { SYS_PTRACE, "ptrace READ's address", 2, IN, 8, { PTRACE_READ, A_WATCHED, 0, A_BUFFER, 8 } },
    { SYS_PTRACE, "ptrace THREADS", 3, OUT, 4, { PTRACE_THREADS, A_WATCHED, 0, 0, 4 } },
    { SYS_LOG_WRITE, "log_write", 0, IN | SIZED, sizeof(struct log_message), { 0 } },
    { SYS_LOG_READ, "log_read", 0, IN | SIZED, sizeof(struct log_query), { 0 } },
};

static long stand_in[A_BUFFER - RW_FILE + 1];

static void open_stand_ins(void) {
    static uint8_t buffer[PAGE] __attribute__((aligned(PAGE)));
    int two[2];
#define SET(which, value) stand_in[(which) - RW_FILE] = (long)(value)
    int fd = open("/tmp/calltest", O_RDWR | O_CREAT | O_TRUNC, 0600);
    write(fd, buffer, 512);
    lseek(fd, 0, SEEK_SET);
    SET(RW_FILE, fd);
    pipe(two);
    SET(A_PIPE_IN, two[0]);
    SET(A_PIPE_OUT, two[1]);
    SET(A_DIR, open("/bin", O_RDONLY | O_DIRECTORY));
    int udp = (int)CALL(SYS_SOCKET, SOCKET_UDP, 0, 0, 0, 0);
    CALL(SYS_BIND, udp, 0, 0, 0, 0);
    fcntl(udp, F_SETFL, O_NONBLOCK);
    SET(A_UDP, udp);
    SET(A_TCP, CALL(SYS_SOCKET, SOCKET_TCP, 0, 0, 0, 0));
    CALL(SYS_SOCKETPAIR, SOCK_STREAM, two, 0, 0, 0);
    SET(A_UNIX, two[0]);
    SET(A_EVENT, CALL(SYS_EVENTFD, 0, EFD_NONBLOCK, 0, 0, 0));
    int l = (int)CALL(SYS_CHANNEL_LISTEN, "/calltest", 0, 0, 0, 0);
    SET(A_CHANNEL, CALL(SYS_CHANNEL_CONNECT, "/calltest", 0, 0, 0, 0));
    SET(A_SERVER, CALL(SYS_CHANNEL_ACCEPT, l, 0, 0, 0, 0));
    struct audio_format format = { .size = sizeof(format), .direction = AUDIO_PLAY, .rate = 48000, .channels = 2 };
    SET(A_AUDIO_OUT, CALL(SYS_AUDIO_OPEN, &format, 0, 0, 0, 0));
    format.direction = AUDIO_RECORD;
    SET(A_AUDIO_IN, CALL(SYS_AUDIO_OPEN, &format, 0, 0, 0, 0));
    int watch = (int)CALL(SYS_DEVICE_WATCH, 0, 0, 0, 0, 0);
    fcntl(watch, F_SETFL, O_NONBLOCK);           /* nothing will change */
    SET(A_DEVICES, watch);
    CALL(SYS_OPENPTY, two, 0, 0, 0, 0);
    SET(A_PTY, two[0]);
    pid_t watched = fork();                      /* it ends when we do */
    if (watched == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0, 0);
        for (;;) raise(SIGSTOP);
    }
    waitpid(watched, NULL, 0);
    SET(A_WATCHED, watched);
    SET(A_PATH, "/tmp/calltest");
    SET(A_BUFFER, buffer);
#undef SET
}

static long with_pointer(const struct pointer *p, uint64_t address) {
    long a[5];
    for (int i = 0; i < 5; i++) {
        a[i] = p->args[i];
        if (a[i] >= RW_FILE && a[i] <= A_BUFFER) a[i] = stand_in[a[i] - RW_FILE];
    }
    a[p->at] = (long)address;
    return CALL(p->nr, a[0], a[1], a[2], a[3], a[4]);
}

static void group_pointers(void) {
    check(abi_version() == INOS_ABI_VERSION, "the kernel's ABI version is ours");
    open_stand_ins();
    uint8_t *page = lone_page(PROT_READ | PROT_WRITE), *constant = lone_page(PROT_READ), *hidden = lone_page(PROT_NONE);
    memset(page, 'x', PAGE);                    /* a string that never ends */
    const struct { const char *name; uint64_t address; } bad[] = {
        { "nothing there", 0x1000 },
        { "a page without rights", (uint64_t)hidden },
        { "the kernel", 0xFFFFFFFF80000000ull },
        { "the kernel's memory", 0xFFFF800000100000ull },
        { "no real address", 0x0000800000000000ull },
        { "the last address", UINT64_MAX },
    };
    int wrong = 0;
    for (size_t i = 0; i < sizeof(pointers) / sizeof(pointers[0]); i++) {
        const struct pointer *p = &pointers[i];
        for (size_t k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
            /* A word that is not aligned is refused before it is looked at. */
            long r = with_pointer(p, bad[k].address), other = p->nr == SYS_FUTEX ? -EINVAL : -EFAULT;
            if (r == -EFAULT || r == other) continue;
            printf("  %s, %s: %ld\n", p->name, bad[k].name, r);
            wrong++;
        }
        /* Its last byte is one too far. A string goes on past the end; the
           last bytes of a path do not matter once it is too long. */
        size_t size = p->size ? p->size : 8;
        uint64_t end = (uint64_t)page + PAGE - size + (p->nr == SYS_FUTEX && p->at == 0 ? 4 : p->size ? 1 : 0);
        if (p->way & SIZED) memcpy((void *)end, &(uint32_t){ (uint32_t)size }, sizeof(uint32_t));
        long r = with_pointer(p, end);
        if (r != -EFAULT && !(p->nr == SYS_WAITPID && r == -ECHILD)) {
            printf("  %s, running off the end: %ld\n", p->name, r);
            wrong++;
        }
        if (p->way & SIZED) memset((void *)end, 'x', sizeof(uint32_t));
        if (p->way == OUT && (r = with_pointer(p, (uint64_t)constant)) != -EFAULT) {
            printf("  %s, a constant: %ld\n", p->name, r);
            wrong++;
        }
    }
    check(wrong == 0, "every call that takes a pointer refuses a bad one with EFAULT");
    int first = open("/dev/null", O_RDONLY), second;
    for (int i = 0; i < 100; i++) CALL(SYS_PIPE, 0x1000, 0, 0, 0, 0);
    for (int i = 0; i < 100; i++) CALL(SYS_SOCKETPAIR, SOCK_STREAM, 0x1000, 0, 0, 0);
    close(first);
    second = open("/dev/null", O_RDONLY);
    check(first == second, "and leaves no descriptor behind");
}

/* ---- Files ------------------------------------------------------------------- */

static void group_paths(void) {
    /* 63 directories that are not there, one in the other: whoever looks for
       the reason must not need more stack for each. */
    char path[128];
    for (int i = 0; i < 126; i += 2) memcpy(path + i, "/q", 2);
    path[126] = '\0';
    struct stat st;
    check(stat(path, &st) < 0 && errno == ENOENT, "stat of a path 63 names deep: ENOENT");
    check(open(path, O_RDWR | O_CREAT, 0600) < 0 && errno == ENOENT, "open of it: ENOENT");
    check(unlink(path) < 0 && errno == ENOENT, "unlink of it: ENOENT");
    check(stat("/etc/passwd/x/y/z", &st) < 0 && errno == ENOTDIR, "a file on the way: ENOTDIR");
    char longer[200];
    memset(longer, 'a', sizeof(longer));
    longer[0] = '/';
    longer[199] = '\0';
    check(stat(longer, &st) < 0 && errno == ENAMETOOLONG, "a path that is too long: ENAMETOOLONG");
    struct stat other;
    check(stat("/", &st) == 0 && stat("/tmp", &other) == 0 && st.st_dev != other.st_dev,
          "st_dev tells file systems apart");
    check(st.st_dev < 1024 && other.st_dev < 1024, "and is a number, not a piece of a kernel address");
}

static void far_writes(const char *path) {
    char what[96];
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    const off_t far[] = { INT64_MAX, INT64_MAX - 1, INT64_MAX / 2 + 1 };
    bool ok = fd >= 0;
    for (int i = 0; i < 3; i++) {
        ok = ok && lseek(fd, far[i], SEEK_SET) == far[i];
        ok = ok && write(fd, "abcd", 4) < 0 && (errno == EFBIG || errno == EIO || errno == ENOSPC);
    }
    char c;
    ok = ok && read(fd, &c, 1) == 0;
    snprintf(what, sizeof(what), "%s: a write at the end of all offsets fails", path);
    check(ok, what);
    lseek(fd, INT64_MAX, SEEK_SET);
    check(lseek(fd, 1, SEEK_CUR) < 0 && errno == EOVERFLOW, "lseek past it: EOVERFLOW");
    check(lseek(fd, INT64_MIN, SEEK_CUR) < 0 && errno == EINVAL, "and to before the start: EINVAL");
    close(fd);
    unlink(path);
}

static void writes_nothing(const char *path) {
    char what[96];
    struct stat st;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    bool ok = fd >= 0 && write(fd, "x", 0) == 0;
    ok = ok && lseek(fd, 1000, SEEK_SET) == 1000 && write(fd, "x", 0) == 0;
    ok = ok && fstat(fd, &st) == 0 && st.st_size == 0;
    snprintf(what, sizeof(what), "%s: a write of 0 bytes does nothing, also past the end", path);
    check(ok, what);
    close(fd);
    unlink(path);
}

static void group_offsets(void) {
    writes_nothing("/tmp/none");
    writes_nothing("/home/none");
    far_writes("/tmp/far");
    far_writes("/home/far");
}

/* ---- Memory ------------------------------------------------------------------ */

static void group_ranges(void) {
    static const struct { long nr; const char *name; long third; } calls[] = {
        { SYS_MUNMAP, "munmap", 0 }, { SYS_MPROTECT, "mprotect", PROT_READ }, { SYS_MSYNC, "msync", MS_SYNC },
        { SYS_MADVISE, "madvise", MADV_WILLNEED }, { SYS_MLOCK, "mlock", 0 }, { SYS_MUNLOCK, "munlock", 0 },
    };
    uint8_t *p = lone_page(PROT_READ | PROT_WRITE);
    p[0] = 7;
    int wrong = 0;
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        /* To the last page, past it, and round to address 0 and up. */
        const uint64_t lengths[] = { -(uint64_t)p - PAGE, -(uint64_t)p - 1, -(uint64_t)p, UINT64_MAX, 1ull << 63 };
        for (int k = 0; k < 5; k++) {
            long r = CALL(calls[i].nr, p, lengths[k], calls[i].third, 0, 0);
            if (r == -EINVAL || r == -ENOMEM) continue;
            printf("  %s of 0x%lx bytes: %ld\n", calls[i].name, (unsigned long)lengths[k], r);
            wrong++;
        }
    }
    check(wrong == 0, "a range that runs past user memory is refused");
    check(p[0] == 7, "and what was there stays");
    int fd = open("/bin/true", O_RDONLY);
    long r = CALL(SYS_MMAP, 0, 2 * PAGE, PROT_READ, MAP_PRIVATE, fd);
    check(r > 0, "a file can be mapped");
    r = call(SYS_MMAP, 0, 2 * PAGE, PROT_READ, MAP_PRIVATE, fd, (long)(0ull - PAGE));
    check(r == -EOVERFLOW, "but not from the end of all offsets: EOVERFLOW");
    r = call(SYS_MMAP, 0, 2 * PAGE, PROT_READ, MAP_SHARED, fd, (long)(0ull - PAGE));
    check(r == -EOVERFLOW, "nor shared");
    close(fd);
    struct { uint64_t sp; int32_t flags, unused; uint64_t size; } ss = { (uint64_t)p, 0, 0, 0ull - 4096 };
    check(CALL(SYS_SIGALTSTACK, &ss, 0, 0, 0, 0) == -EFAULT, "a signal stack that wraps around: EFAULT");
}

static void group_shared(void) {
    /* MAP_POPULATE maps the object's pages, not others. */
    int fd = shm_open("/calltest", O_CREAT | O_RDWR, 0600);
    ftruncate(fd, 4 << 20);
    uint8_t *a = mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
    uint8_t *b = mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    a[5000] = 42;
    check(b[5000] == 42, "MAP_SHARED with MAP_POPULATE is shared");
    munmap(a, 4 << 20);
    munmap(b, 4 << 20);
    close(fd);
    shm_unlink("/calltest");

    /* What was written before mprotect takes the right away still counts. */
    fd = open("/tmp/shared", O_CREAT | O_TRUNC | O_RDWR, 0600);
    write(fd, "old text", 8);
    char *m = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    memcpy(m, "new", 3);
    mprotect(m, PAGE, PROT_READ);
    munmap(m, PAGE);
    char text[9] = { 0 };
    lseek(fd, 0, SEEK_SET);
    read(fd, text, 8);
    check(strcmp(text, "new text") == 0, "a shared page written, then made read-only, reaches the file");
    close(fd);
    unlink("/tmp/shared");

    /* Calls that fail after they found the object let go of it. */
    long before = 0;
    for (int round = 0; round < 6; round++) {
        if (round == 1) before = free_kb();     /* the first fills the kernel's caches */
        fd = shm_open("/calltest", O_CREAT | O_RDWR, 0600);
        ftruncate(fd, 2 << 20);
        a = mmap(NULL, 2 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        memset(a, 1, 2 << 20);
        munmap(a, 2 << 20);
        mmap((void *)PAGE, PAGE, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0);     /* no such place */
        int fds[64], n = 0;
        while (n < 64 && (fds[n] = dup(fd)) >= 0) n++;
        shm_open("/calltest", O_RDWR, 0);                   /* EMFILE */
        while (n > 0) close(fds[--n]);
        close(fd);
        shm_unlink("/calltest");
    }
    check(before - free_kb() < 1024, "failed mmap and shm_open calls keep no memory");
}

/* ---- Numbers that mean processes --------------------------------------------- */

static void group_processes(void) {
    check(CALL(SYS_GETPRIORITY, PRIO_PROCESS, -4, 0, 0, 0) == -ESRCH, "getpriority of process -4: ESRCH");
    check(CALL(SYS_SETPRIORITY, PRIO_PROCESS, -512, 0, 0, 0) == -ESRCH, "setpriority of process -512: ESRCH");
    check(CALL(SYS_KILL, INT64_MIN, 0, 0, 0, 0) == -ESRCH, "kill of the smallest number: ESRCH");
    check(CALL(SYS_KILL, -(1ll << 32) - getpgid(0), 0, 0, 0, 0) == -ESRCH, "kill of a group past 32 bits: ESRCH");
    pid_t pid = fork();
    if (pid == 0) {
        long left = CALL(SYS_ALARM, UINT64_MAX / 100 + 1, 0, 0, 0, 0);
        usleep(50000);
        _exit(left == 0 && CALL(SYS_ALARM, 0, 0, 0, 0, 0) > 1000000 ? 0 : 1);
    }
    int status;
    waitpid(pid, &status, 0);
    check(status == 0, "alarm in a thousand million years does not come at once");

    /* Process groups: what a terminal's Ctrl+C reaches. A program without
       rights must not get into one of another session. */
    pid_t victim = fork();
    if (victim == 0) {
        setsid();
        for (;;) pause();
    }
    usleep(20000);
    pid = fork();
    if (pid == 0) {
        if (setgid(NOBODY) != 0 || setuid(NOBODY) != 0) _exit(5);
        if (setpgid(0, victim) == 0 || errno != EPERM) _exit(1);
        if (setpgid(0, 0) != 0 || getpgid(0) != getpid()) _exit(2);
        pid_t child = fork();
        if (child == 0) {
            usleep(20000);
            setsid();
            if (setpgid(0, victim) == 0 || errno != EPERM) _exit(1);
            int fds[2];
            CALL(SYS_OPENPTY, fds, 0, 0, 0, 0);
            CALL(SYS_IOCTL, fds[1], TIOCSCTTY, 0, 0, 0);
            signal(SIGQUIT, SIG_IGN);
            write(fds[0], "\034", 1);           /* Ctrl+\ to our own group */
            _exit(0);
        }
        waitpid(child, &status, 0);
        _exit(status == 0 ? 0 : 3);
    }
    waitpid(pid, &status, 0);
    check(status == 0, "setpgid into another session's group: EPERM");
    check(waitpid(victim, &status, WNOHANG) == 0, "so a terminal cannot signal another user's programs");
    kill(victim, SIGKILL);
    waitpid(victim, &status, 0);
    /* What a shell does with a pipeline still works. */
    pid_t one = fork();
    if (one == 0) for (;;) pause();
    pid_t two = fork();
    if (two == 0) for (;;) pause();
    check(setpgid(one, one) == 0 && setpgid(two, one) == 0 && getpgid(two) == one, "but children may share one");
    kill(one, SIGKILL);
    kill(two, SIGKILL);
    waitpid(one, &status, 0);
    waitpid(two, &status, 0);
}

/* ---- Threads at once ----------------------------------------------------------- */

static volatile int go, shared_fd;
static int results[4];

/* ---- Disks themselves -------------------------------------------------------- */

/* ata0 is the disk that INOS runs from. */
static void group_disks(void) {
    static uint8_t sector[512];
    check(disk_read("ata0", 1, 1, sector) == 1, "disk_read of a sector");
    check(CALL(SYS_DISK_READ, "ata0", 1, 1, 0xFFFFFFFF80000000ull, 0) == -EFAULT, "disk_read into the kernel: EFAULT");
    check(CALL(SYS_DISK_READ, "ata0", 1, DISK_SECTORS_MAX + 1, sector, 0) == -EINVAL, "disk_read of too much: EINVAL");
    check(CALL(SYS_DISK_READ, "ata0", 1, (1ll << 32) + 1, sector, 0) == -EINVAL, "disk_read of a count past 32 bits: EINVAL");
    check(CALL(SYS_DISK_READ, "ata0", UINT64_MAX, 1, sector, 0) == -EINVAL, "disk_read past the end: EINVAL");
    check(CALL(SYS_DISK_READ, "ata0", UINT64_MAX, 2, sector, 0) == -EINVAL, "disk_read around the end of all numbers: EINVAL");
    check(disk_read("nosuch", 0, 1, sector) < 0 && errno == ENODEV, "disk_read of no disk: ENODEV");
    check(disk_write("ata0", 1, 1, sector) < 0 && errno == EBUSY, "disk_write to a mounted disk: EBUSY");
    struct disk_crypt a = { .size = sizeof(a), .action = DISK_CRYPT_OPEN, .disk = "ata0", .sectors = 8, .sector_size = 512, .key_bytes = 64 };
    check(disk_crypt(&a) < 0 && errno == EBUSY, "disk_crypt of a mounted disk: EBUSY");
    a.key_bytes = UINT32_MAX;
    check(disk_crypt(&a) < 0 && errno == EINVAL, "disk_crypt with a key that is too long: EINVAL");
    a.action = 77;
    check(disk_crypt(&a) < 0 && errno == EINVAL, "disk_crypt that does nothing known: EINVAL");
    pid_t pid = fork();
    if (pid == 0) {
        if (setgid(NOBODY) != 0 || setuid(NOBODY) != 0) _exit(5);
        if (disk_read("ata0", 1, 1, sector) >= 0 || errno != EPERM) _exit(1);
        if (disk_write("ata0", 1, 1, sector) >= 0 || errno != EPERM) _exit(2);
        if (disk_crypt(&a) >= 0 || errno != EPERM) _exit(3);
        if (mount_flags("ata0", "/tmp/m", NULL, MOUNT_WRITE) >= 0 || errno != EPERM) _exit(4);
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    check(status == 0, "all of them for a user without rights: EPERM");
}

static void *bind_one(void *arg) {
    long i = (long)arg;
    while (!go) { }
    results[i] = (int)CALL(SYS_BIND, shared_fd, 7100 + i, 0, 0, 0);
    return NULL;
}

static void *fork_one(void *arg) {
    while (!go) { }
    for (int i = 0; i < 3; i++) {
        pid_t pid = fork();
        if (pid == 0) _exit(0);
        if (pid > 0) __atomic_add_fetch((int *)arg, 1, __ATOMIC_SEQ_CST);
    }
    return NULL;
}

static void *connect_one(void *arg) {
    struct net_address nobody_listens = { .ip = 0x7F000001, .port = 9 };
    while (!go) { }
    for (int i = 0; i < 20; i++) {
        if ((long)arg) CALL(SYS_CONNECT, shared_fd, &nobody_listens, 0, 0, 0);
        else CALL(SYS_SENDTO, shared_fd, "x", 1, 0, 0);
    }
    return NULL;
}

static void together(void *(*fn)(void *), void *const args[], int count) {
    pthread_t t[4];
    go = 0;
    for (int i = 0; i < count; i++) pthread_create(&t[i], NULL, fn, args[i]);
    go = 1;
    for (int i = 0; i < count; i++) pthread_join(t[i], NULL);
}

static void group_threads(void) {
    /* One socket has one port, whoever is first; both are free afterwards. */
    int twice = 0, lost = 0;
    for (int round = 0; round < 300; round++) {
        shared_fd = (int)CALL(SYS_SOCKET, SOCKET_UDP, 0, 0, 0, 0);
        together(bind_one, (void *[]){ (void *)0, (void *)1 }, 2);
        if (results[0] == 0 && results[1] == 0) twice++;
        close(shared_fd);
        for (int i = 0; i < 2; i++) {
            int fd = (int)CALL(SYS_SOCKET, SOCKET_UDP, 0, 0, 0, 0);
            if (CALL(SYS_BIND, fd, 7100 + i, 0, 0, 0) != 0) lost++;
            close(fd);
        }
    }
    if (twice || lost) printf("  two binds worked %d times, %d ports were lost\n", twice, lost);
    check(twice == 0 && lost == 0, "two threads that bind one socket: one of them does");

    for (int round = 0; round < 10; round++) {
        shared_fd = (int)CALL(SYS_SOCKET, SOCKET_TCP, 0, 0, 0, 0);
        together(connect_one, (void *[]){ (void *)1, (void *)1, (void *)0 }, 3);
        close(shared_fd);
    }
    check(true, "threads that connect and use one socket");

    int missing = 0;
    for (int round = 0; round < 40; round++) {
        int made = 0, found = 0;
        together(fork_one, (void *[]){ &made, &made, &made, &made }, 4);
        while (waitpid(-1, NULL, 0) > 0) found++;
        missing += made - found;
    }
    if (missing) printf("  %d children were lost\n", missing);
    check(missing == 0, "threads that fork at once: every child can be waited for");
}

/* ---- Standard input ------------------------------------------------------------- */

static long total;

static void *read_some(void *arg) {
    (void)arg;
    char c[7];
    ssize_t n;
    while (!go) { }
    while ((n = read(0, c, sizeof(c))) > 0) __atomic_add_fetch(&total, n, __ATOMIC_SEQ_CST);
    return NULL;
}

static int read_stdin(long size) {
    together(read_some, (void *[]){ NULL, NULL, NULL, NULL }, 4);
    if (total != size) printf("  read %ld bytes of %ld\n", total, size);
    check(total == size, "threads that read one standard input get each byte once");
    return failed ? 1 : 0;
}

static const struct { const char *name; void (*run)(void); bool nobody; } groups[] = {
    { "pointers", group_pointers, false }, { "paths", group_paths, true }, { "offsets", group_offsets, false },
    { "ranges", group_ranges, true }, { "shared", group_shared, false }, { "processes", group_processes, false }, { "disks", group_disks, false },
    { "threads", group_threads, true },
};

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "stdin") == 0) return read_stdin(atol(argv[2]));
    int bad = 0;
    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        bool wanted = argc < 2;
        for (int k = 1; k < argc; k++) if (strcmp(argv[k], groups[i].name) == 0) wanted = true;
        if (!wanted) continue;
        printf("%s:\n", groups[i].name);
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            if (groups[i].nobody && (setgid(NOBODY) != 0 || setuid(NOBODY) != 0)) _exit(2);
            groups[i].run();
            fflush(stdout);
            _exit(failed ? 1 : 0);
        }
        int status;
        waitpid(pid, &status, 0);
        if (status == 0) continue;
        bad++;
        if (WIFSIGNALED(status)) printf("  FAILED  the program was ended by signal %d\n", WTERMSIG(status));
    }
    unlink("/tmp/calltest");
    printf("calltest: %s\n", bad ? "FAILED" : "every group passed");
    return bad ? 1 : 0;
}
