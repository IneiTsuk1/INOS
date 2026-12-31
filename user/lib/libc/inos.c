/* inos's own calls and the printing helpers (inos.h). */
#include "libc.h"
#include "sys/syscall.h"
#include "sys/mman.h"
#include "sys/stat.h"

/* argv, kept by __libc_start, for args(). */
int __argc;
char **__argv;

int64_t args(char *buffer, uint64_t size) {
    uint64_t at = 0;
    if (size == 0) return -1;
    for (int i = 1; i < __argc; i++) {
        size_t n = strlen(__argv[i]);
        if (at + n + (i > 1) + 1 > size) {
            errno = ERANGE;
            return -1;
        }
        if (i > 1) buffer[at++] = ' ';
        memcpy(buffer + at, __argv[i], n);
        at += n;
    }
    buffer[at] = '\0';
    return (int64_t)at;
}

uint64_t uptime(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

char *text_trim(char *text) {
    while (*text && isspace((unsigned char)*text)) text++;
    size_t n = strlen(text);
    while (n > 0 && isspace((unsigned char)text[n - 1])) text[--n] = '\0';
    return text;
}

bool is_directory(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int nice(int value) {
    /* inos's nice sets the value (-10 to 10), as the shell's nice does. */
    return setpriority(PRIO_PROCESS, 0, value);
}

/* Where the heap starts: random with ASLR, so __libc_start asks the
   kernel before anything has moved the end. */
static uintptr_t heap_start;

void *memory(uint64_t pages) {
    if (brk((void *)(heap_start + pages * 4096)) < 0) return (void *)-1;
    return (void *)heap_start;
}

int vmstat(struct vm_stats *out) {
    return (int)__syscall_ret(__syscall1(SYS_VMSTAT, out));
}

int syscall_stats(struct syscall_stat *out, int count) {
    return (int)__syscall_ret(__syscall2(SYS_SYSCALL_STATS, out, count));
}

int mount(const char *source, const char *path, const char *type) {
    return (int)__syscall_ret(__syscall3(SYS_MOUNT, (long)source, (long)path, (long)type));
}

int mount_flags(const char *source, const char *path, const char *type, int flags) {
    return (int)__syscall_ret(__syscall4(SYS_MOUNT_FLAGS, (long)source, (long)path, (long)type, flags));
}

ssize_t disk_read(const char *disk, uint64_t sector, unsigned count, void *buffer) {
    return __syscall_ret(__syscall4(SYS_DISK_READ, (long)disk, (long)sector, count, (long)buffer));
}

ssize_t disk_write(const char *disk, uint64_t sector, unsigned count, const void *buffer) {
    return __syscall_ret(__syscall4(SYS_DISK_WRITE, (long)disk, (long)sector, count, (long)buffer));
}

int disk_crypt(struct disk_crypt *request) {
    return (int)__syscall_ret(__syscall1(SYS_DISK_CRYPT, request));
}

int umount(const char *path) {
    return (int)__syscall_ret(__syscall1(SYS_UMOUNT, path));
}

int64_t ping(uint32_t ip, uint64_t ms, uint32_t *ttl) {
    return __syscall_ret(__syscall3(SYS_PING, (long)ip, (long)ms, (long)ttl));
}

int net_renew(void) {
    return (int)__syscall_ret(__syscall0(SYS_NET_RENEW));
}

int deny(int what, int flags) {
    return (int)__syscall_ret(__syscall2(SYS_DENY, what, flags));
}

int module_load(const char *path) {
    return (int)__syscall_ret(__syscall1(SYS_MODULE_LOAD, path));
}

int module_unload(const char *name) {
    return (int)__syscall_ret(__syscall1(SYS_MODULE_UNLOAD, name));
}

int display_open(struct display_info *info) {
    return (int)__syscall_ret(__syscall1(SYS_DISPLAY_OPEN, info));
}

int display_info(int display, struct display_info *info) {
    return (int)__syscall_ret(__syscall2(SYS_DISPLAY_INFO, display, info));
}

uint32_t *display_map(int display, const struct display_info *info) {
    void *p = mmap(NULL, (size_t)info->pitch * info->height, PROT_READ | PROT_WRITE, MAP_SHARED, display, 0);
    return p == MAP_FAILED ? NULL : p;
}

int display_present(int display, int x, int y, int width, int height) {
    return (int)__syscall_ret(__syscall6(SYS_DISPLAY_PRESENT, display, x, y, width, height, 0));
}

int display_show(int display, const struct display_rect *parts, int count) {
    return (int)__syscall_ret(__syscall3(SYS_DISPLAY_SHOW, display, (long)parts, count));
}

int display_draw(int display, const struct display_draw *commands, int count) {
    return (int)__syscall_ret(__syscall3(SYS_DISPLAY_DRAW, display, (long)commands, count));
}

int display_cursor(int display, int x, int y, bool visible) {
    return (int)__syscall_ret(__syscall4(SYS_DISPLAY_CURSOR, display, x, y, visible));
}

int channel_listen(const char *name) { return (int)__syscall_ret(__syscall1(SYS_CHANNEL_LISTEN, name)); }
int channel_connect(const char *name) { return (int)__syscall_ret(__syscall1(SYS_CHANNEL_CONNECT, name)); }
int channel_connect_wait(const char *name) {
    int channel = channel_connect(name);
    for (int i = 0; channel < 0 && errno == EAGAIN && i < 200; i++) {
        usleep(5000);
        channel = channel_connect(name);
    }
    return channel;
}

int channel_accept(int listener) { return (int)__syscall_ret(__syscall1(SYS_CHANNEL_ACCEPT, listener)); }

ssize_t channel_send(int channel, const void *data, size_t length, int fd) {
    return __syscall_ret(__syscall4(SYS_CHANNEL_SEND, channel, (long)data, (long)length, fd));
}

ssize_t channel_receive(int channel, void *buffer, size_t size, int *fd) {
    return __syscall_ret(__syscall4(SYS_CHANNEL_RECEIVE, channel, (long)buffer, (long)size, (long)fd));
}

int channel_peer(int channel, struct channel_peer *peer) {
    return (int)__syscall_ret(__syscall2(SYS_CHANNEL_PEER, channel, peer));
}

int channel_app(int channel, char *folder, size_t size) {
    return (int)__syscall_ret(__syscall3(SYS_CHANNEL_APP, channel, (long)folder, (long)size));
}

int eventfd(unsigned count, int flags) { return (int)__syscall_ret(__syscall2(SYS_EVENTFD, count, flags)); }
int eventfd_read(int fd, eventfd_t *value) { return read(fd, value, sizeof(*value)) == sizeof(*value) ? 0 : -1; }
int eventfd_write(int fd, eventfd_t value) { return write(fd, &value, sizeof(value)) == sizeof(value) ? 0 : -1; }

int socketpair(int domain, int type, int protocol, int fds[2]) {
    if (domain != AF_UNIX || protocol != 0) {
        errno = domain != AF_UNIX ? EOPNOTSUPP : EPROTONOSUPPORT;
        return -1;
    }
    return (int)__syscall_ret(__syscall2(SYS_SOCKETPAIR, type, fds));
}

int unix_socket(int type) { return (int)__syscall_ret(__syscall1(SYS_UNIX_SOCKET, type)); }
int unix_bind(int s, const char *path) { return (int)__syscall_ret(__syscall2(SYS_UNIX_BIND, s, path)); }
int unix_listen(int s, int backlog) { return (int)__syscall_ret(__syscall2(SYS_UNIX_LISTEN, s, backlog)); }
int unix_accept(int s, int flags) { return (int)__syscall_ret(__syscall2(SYS_UNIX_ACCEPT, s, flags)); }
int unix_connect(int s, const char *path) { return (int)__syscall_ret(__syscall2(SYS_UNIX_CONNECT, s, path)); }
int unix_shutdown(int s, int how) { return (int)__syscall_ret(__syscall2(SYS_UNIX_SHUTDOWN, s, how)); }
int unix_peer(int s, struct unix_peer *peer) { return (int)__syscall_ret(__syscall2(SYS_UNIX_PEER, s, peer)); }

ssize_t unix_send(int s, const void *data, size_t length, int flags, int fd) {
    return __syscall_ret(__syscall6(SYS_UNIX_SEND, s, (long)data, (long)length, flags, fd, 0));
}

ssize_t unix_receive(int s, void *buffer, size_t size, int flags, int *fd) {
    return __syscall_ret(__syscall6(SYS_UNIX_RECEIVE, s, (long)buffer, (long)size, flags, (long)fd, 0));
}

int socket(int type) { return (int)__syscall_ret(__syscall1(SYS_SOCKET, type)); }
int bind(int s, uint16_t port) { return (int)__syscall_ret(__syscall2(SYS_BIND, s, port)); }
int listen(int s) { return (int)__syscall_ret(__syscall1(SYS_LISTEN, s)); }
int accept(int s, struct net_address *from) {
    return (int)__syscall_ret(__syscall2(SYS_ACCEPT, s, from));
}
int connect(int s, const struct net_address *to) {
    return (int)__syscall_ret(__syscall2(SYS_CONNECT, s, to));
}
ssize_t sendto(int s, const void *data, size_t length, const struct net_address *to) {
    return __syscall_ret(__syscall4(SYS_SENDTO, s, (long)data, (long)length, (long)to));
}
ssize_t recvfrom(int s, void *buffer, size_t size, struct net_address *from) {
    return __syscall_ret(__syscall4(SYS_RECVFROM, s, (long)buffer, (long)size, (long)from));
}
int setsockopt(int s, int level, int option, const void *value, uint32_t size) {
    return (int)__syscall_ret(__syscall5(SYS_SETSOCKOPT, s, level, option, (long)value, size));
}
int getsockopt(int s, int level, int option, void *value, uint32_t *size) {
    return (int)__syscall_ret(__syscall5(SYS_GETSOCKOPT, s, level, option, (long)value, (long)size));
}
int shutdown(int s, int how) { return (int)__syscall_ret(__syscall2(SYS_SHUTDOWN, s, how)); }
int getsockname(int s, struct net_address *ours) {
    return (int)__syscall_ret(__syscall2(SYS_GETSOCKNAME, s, ours));
}
int getpeername(int s, struct net_address *theirs) {
    return (int)__syscall_ret(__syscall2(SYS_GETPEERNAME, s, theirs));
}
int64_t ping_address(const struct net_address *to, uint64_t ms, uint32_t *ttl) {
    return __syscall_ret(__syscall3(SYS_PING_ADDRESS, (long)to, (long)ms, (long)ttl));
}
int net_configure(const struct net_setup *setup) {
    return (int)__syscall_ret(__syscall1(SYS_NET_CONFIGURE, setup));
}
int timeout(int s, uint64_t ms) { return (int)__syscall_ret(__syscall2(SYS_SOCKTIMEOUT, s, ms)); }

void print(const char *text) {
    write(STDOUT_FILENO, text, strlen(text));
}

void print_error(const char *text) {
    write(STDERR_FILENO, text, strlen(text));
}

void print_number(uint64_t value) {
    char digits[20];
    int count = 0;
    do {
        digits[19 - count++] = '0' + value % 10;
        value /= 10;
    } while (value);
    write(STDOUT_FILENO, digits + 20 - count, count);
}

void print_hex(uint64_t value) {
    char digits[18] = "0x";
    for (int i = 0; i < 16; i++) {
        digits[17 - i] = "0123456789abcdef"[value & 0xF];
        value >>= 4;
    }
    write(STDOUT_FILENO, digits, 18);
}

unsigned abi_version(void) {
    const volatile struct inos_vdata *v = (const volatile struct inos_vdata *)INOS_VDATA_ADDRESS;
    return v->magic == INOS_VDATA_MAGIC ? (unsigned)v->abi_version : 0;
}

/* A program for another major version of the ABI would misread what this
   kernel tells it: better not to start. */
static void check_abi(const char *name) {
    unsigned kernel = abi_version();
    if (kernel == 0 || kernel >> 16 == INOS_ABI_MAJOR) return;
    dprintf(STDERR_FILENO, "%s: made for version %d of the system calls, and this kernel has %u\n",
            name ? name : "?", INOS_ABI_MAJOR, kernel >> 16);
    _exit(126);
}

/* Where _start (user/start.c) goes: keep argv and the environment, run
   main, and exit with what it returns. */
int main(int argc, char **argv, char **envp);

/* Those of shared libraries: user/ld has them. A program in one file has none. */
__attribute__((weak)) void __run_constructors(void);

__attribute__((noreturn)) void __libc_start(int argc, char **argv, char **envp) {
    __pthread_init();                           /* the first thread's block: errno lives there */
    __argc = argc;
    __argv = argv;
    environ = envp;
    check_abi(argc > 0 ? argv[0] : NULL);
    heap_start = (uintptr_t)sbrk(0);
    if (__run_constructors) __run_constructors();
    exit(main(argc, argv, envp));
}
