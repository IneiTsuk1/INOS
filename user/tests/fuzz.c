/* fuzz [SECONDS [SEED [FIRST LAST]]]: call system calls with random and awkward
   arguments, to find kernel bugs (item 72). The kernel must never crash,
   hang, leak memory or give away its addresses, whatever a program passes
   it; a program may crash itself (a random munmap or sigreturn will), and
   that is fine.

   The calls are made by child processes running as the user nobody
   (65534), each in /tmp/fuzz with its standard files on /dev/null, so
   they cannot harm the disk or the console. Each child makes up to
   CALLS_PER_CHILD calls; one that blocks for too long (pause, a futex,
   a sleep of a year) is killed and a new one starts with the next seed.
   The seed also chooses what kind of child it is:

     random    any number, with any six arguments: what the kernel refuses
     shaped    calls as `calls` below describes them, on open files of every
               kind, with one argument in WRONG_ARGUMENT wrong: what it does when
               most of a call is right, and the state that calls leave for others
     threads   shaped calls by three threads that share the files, the memory
               and the arguments, so that they change under a call

   After each call the result must be one that exists, and what the kernel
   filled in must have none of its addresses. A child writes down its last
   calls in memory it shares with fuzz, which shows them if something was
   wrong. At the end the kernel's free memory is compared with before. */
#include "libc.h"
#include "dirent.h"
#include "poll.h"
#include "pthread.h"
#include "pty.h"
#include "sys/mman.h"
#include "sys/ptrace.h"
#include "sys/syscall.h"
#include "sys/un.h"

#define CALLS_PER_CHILD 2000
#define CHILD_TIME_MS   500         /* longer than this: killed */
#define KILL_TIME_MS    10000       /* a killed child must be gone by then */
#define PAGE            4096
#define BUFFER_SIZE     65536
#define ARENA_PAGES     64
#define ARENA_SPARE     32          /* after them: a long munmap must not take our stacks */
#define THREADS         3
#define WRONG_ARGUMENT  16
#define LAST_CALLS      8
#define NOBODY          65534
#define LEAK_LIMIT_KB   1024        /* more memory gone than this: a leak */

/* What each argument of a call is, a letter each. */
/*   f  a descriptor                    p  a path
     N  a network socket                U  a Unix socket
     C  a channel                       I  an IPv4 address
     B  the path of a Unix socket
     i  bytes or a structure to read    o  a buffer for data
     K  a structure the kernel fills in with what it knows: no address of its
        own may be there
     s  a length                        l  an offset in a file
     r  the length of a range of pages: rarely wrong, as a munmap that is much
        too long takes the program's own stacks
     m  a page of the arena, which is there to be unmapped and protected
     n  a small number, or flags        g  permission bits
     O  open flags                      P  PROT_ bits
     M  MAP_ flags                      d  a process
     u  a user                          S  a signal
     w  a short time in ms              t  a short struct timespec, or none
     z  a name for a channel or shared memory
     a  a struct net_address            A  the length of an int
     v  a struct pollfd array           h  a struct inos_sigaction
     k  a struct inos_stack             q  a struct spawn_request
     c  an ioctl request                F  a command of fcntl
     x  a futex operation               y  a socket type
     j  a struct sched_attr            E  a struct audio_format
     L  a struct log_message            Q  a struct log_query
     T  a ptrace request               V  the program that we debug
     W  an address in it               D  data for ptrace
     H  options for waitpid: it must not wait for the program that we debug
     e  code for a thread, which ends at once
   and before them, ! for a call that would spoil the child for the others:
   it is made less often, and with !! hardly ever. */
struct call {
    int number;
    const char *name, *arguments;
};

static const struct call calls[] = {
    { SYS_READ, "read", "fos" }, { SYS_WRITE, "write", "fis" }, { SYS_OPEN, "open", "pOg" },
    { SYS_CLOSE, "close", "!f" }, { SYS_LSEEK, "lseek", "fln" }, { SYS_STAT, "stat", "pK" },
    { SYS_FSTAT, "fstat", "fK" }, { SYS_LSTAT, "lstat", "pK" }, { SYS_ACCESS, "access", "pn" },
    { SYS_DUP, "dup", "f" }, { SYS_DUP2, "dup2", "ff" }, { SYS_PIPE, "pipe", "K" },
    { SYS_PIPE2, "pipe2", "KO" }, { SYS_GETDENTS, "getdents", "fKs" }, { SYS_MKDIR, "mkdir", "pg" },
    { SYS_RMDIR, "rmdir", "p" }, { SYS_UNLINK, "unlink", "p" }, { SYS_RENAME, "rename", "pp" },
    { SYS_LINK, "link", "pp" }, { SYS_SYMLINK, "symlink", "pp" }, { SYS_READLINK, "readlink", "pos" },
    { SYS_CHDIR, "chdir", "p" }, { SYS_GETCWD, "getcwd", "os" }, { SYS_UMASK, "umask", "!g" },
    { SYS_CHMOD, "chmod", "pg" }, { SYS_FCHMOD, "fchmod", "fg" }, { SYS_CHOWN, "chown", "puu" },
    { SYS_FCHOWN, "fchown", "fuu" }, { SYS_SYNC, "sync", "!" }, { SYS_FCNTL, "fcntl", "fFO" },
    { SYS_FTRUNCATE, "ftruncate", "fs" }, { SYS_POLL, "poll", "vnw" }, { SYS_IOCTL, "ioctl", "fci" },
    { SYS_STATVFS, "statvfs", "pK" }, { SYS_MOUNT, "mount", "zpz" }, { SYS_MOUNT_FLAGS, "mount_flags", "zpzn" }, { SYS_UMOUNT, "umount", "p" },
    { SYS_DISK_READ, "disk_read", "zlno" }, { SYS_DISK_WRITE, "disk_write", "zlni" }, { SYS_DISK_CRYPT, "disk_crypt", "i" },
    { SYS_WAITPID, "waitpid", "dKH" }, { SYS_GETPID, "getpid", "" }, { SYS_GETPPID, "getppid", "" },
    { SYS_KILL, "kill", "dS" }, { SYS_SCHED_YIELD, "sched_yield", "" }, { SYS_NANOSLEEP, "nanosleep", "to" },
    { SYS_GETPRIORITY, "getpriority", "nd" }, { SYS_SETPRIORITY, "setpriority", "ndn" },
    { SYS_GETRLIMIT, "getrlimit", "no" }, { SYS_SETRLIMIT, "setrlimit", "!ni" },
    { SYS_SETSID, "setsid", "!" }, { SYS_GETSID, "getsid", "d" }, { SYS_SETPGID, "setpgid", "dd" },
    { SYS_GETPGID, "getpgid", "d" }, { SYS_SCHED_SETAFFINITY, "sched_setaffinity", "dsi" },
    { SYS_SCHED_GETAFFINITY, "sched_getaffinity", "dso" }, { SYS_GETCPU, "getcpu", "KK" },
    { SYS_SCHED_SETATTR, "sched_setattr", "dj" }, { SYS_SCHED_GETATTR, "sched_getattr", "dj" },
    { SYS_CPU_LIMIT, "cpu_limit", "!dn" },
    { SYS_THREAD_SPAWN, "thread_spawn", "emnom" }, { SYS_GETTID, "gettid", "" },
    { SYS_SET_TLS, "set_tls", "!m" }, { SYS_FUTEX, "futex", "ixnt" },
    { SYS_MMAP, "mmap", "mrPMfl" }, { SYS_MUNMAP, "munmap", "mr" }, { SYS_MPROTECT, "mprotect", "mrP" },
    { SYS_BRK, "brk", "!m" }, { SYS_MLOCK, "mlock", "mr" }, { SYS_MUNLOCK, "munlock", "mr" },
    { SYS_MSYNC, "msync", "mrn" }, { SYS_MADVISE, "madvise", "mrn" },
    { SYS_SIGACTION, "sigaction", "Sho" }, { SYS_SIGPROCMASK, "sigprocmask", "nio" },
    { SYS_SIGPENDING, "sigpending", "K" }, { SYS_SIGSUSPEND, "sigsuspend", "!!i" },
    { SYS_SIGALTSTACK, "sigaltstack", "ko" }, { SYS_PAUSE, "pause", "!!" },
    { SYS_SIGRETURN, "sigreturn", "!!" }, { SYS_ALARM, "alarm", "n" },
    { SYS_GETUID, "getuid", "" }, { SYS_GETEUID, "geteuid", "" }, { SYS_GETGID, "getgid", "" },
    { SYS_GETEGID, "getegid", "" }, { SYS_SETUID, "setuid", "u" }, { SYS_SETEUID, "seteuid", "u" },
    { SYS_SETGID, "setgid", "u" }, { SYS_SETEGID, "setegid", "u" },
    { SYS_CAPABILITIES, "capabilities", "!nn" },
    { SYS_UNAME, "uname", "K" }, { SYS_GETTIMEOFDAY, "gettimeofday", "KK" },
    { SYS_CLOCK_GETTIME, "clock_gettime", "nK" }, { SYS_CLOCK_GETRES, "clock_getres", "nK" },
    { SYS_CLOCK_NANOSLEEP, "clock_nanosleep", "nnto" }, { SYS_SYSINFO, "sysinfo", "K" },
    { SYS_GETRANDOM, "getrandom", "osn" }, { SYS_REBOOT, "reboot", "n" },
    { SYS_SOCKET, "socket", "y" }, { SYS_BIND, "bind", "Nw" }, { SYS_LISTEN, "listen", "Nn" },
    { SYS_ACCEPT, "accept", "NK" }, { SYS_CONNECT, "connect", "Na" }, { SYS_SENDTO, "sendto", "Nisa" },
    { SYS_RECVFROM, "recvfrom", "Noso" }, { SYS_SOCKTIMEOUT, "socktimeout", "Nw" },
    { SYS_PING, "ping", "IwK" }, { SYS_NET_RENEW, "net_renew", "" },
    { SYS_SETSOCKOPT, "setsockopt", "NnniA" }, { SYS_GETSOCKOPT, "getsockopt", "Nnnoi" },
    { SYS_SHUTDOWN, "shutdown", "Nn" }, { SYS_GETSOCKNAME, "getsockname", "NK" },
    { SYS_GETPEERNAME, "getpeername", "NK" }, { SYS_PING_ADDRESS, "ping_address", "awK" },
    { SYS_NET_CONFIGURE, "net_configure", "i" },
    { SYS_SHM_OPEN, "shm_open", "zOg" }, { SYS_SHM_UNLINK, "shm_unlink", "z" },
    { SYS_CHANNEL_LISTEN, "channel_listen", "z" }, { SYS_CHANNEL_CONNECT, "channel_connect", "z" },
    { SYS_CHANNEL_ACCEPT, "channel_accept", "C" }, { SYS_CHANNEL_SEND, "channel_send", "Cisf" },
    { SYS_CHANNEL_RECEIVE, "channel_receive", "Coso" }, { SYS_CHANNEL_PEER, "channel_peer", "CK" },
    { SYS_OPENPTY, "openpty", "K" }, { SYS_EVENTFD, "eventfd", "nO" },
    { SYS_SOCKETPAIR, "socketpair", "yK" }, { SYS_UNIX_SOCKET, "unix_socket", "y" },
    { SYS_UNIX_BIND, "unix_bind", "Up" }, { SYS_UNIX_LISTEN, "unix_listen", "Un" },
    { SYS_UNIX_ACCEPT, "unix_accept", "UO" }, { SYS_UNIX_CONNECT, "unix_connect", "UB" },
    { SYS_UNIX_SEND, "unix_send", "Uisnf" }, { SYS_UNIX_RECEIVE, "unix_receive", "Uosno" },
    { SYS_UNIX_SHUTDOWN, "unix_shutdown", "Un" }, { SYS_UNIX_PEER, "unix_peer", "UK" },
    { SYS_SPAWN, "spawn", "!q" }, { SYS_VMSTAT, "vmstat", "K" },
    { SYS_SYSCALL_STATS, "syscall_stats", "Kn" }, { SYS_DISPLAY_OPEN, "display_open", "K" },
    { SYS_DISPLAY_PRESENT, "display_present", "fnnss" }, { SYS_DISPLAY_CURSOR, "display_cursor", "fnnn" },
    { SYS_DISPLAY_SHOW, "display_show", "fKn" }, { SYS_DISPLAY_DRAW, "display_draw", "fKn" },
    { SYS_DISPLAY_INFO, "display_info", "fK" }, { SYS_DENY, "deny", "!nn" },
    { SYS_MODULE_LOAD, "module_load", "p" }, { SYS_MODULE_UNLOAD, "module_unload", "z" },
    { SYS_DEVICE_WATCH, "device_watch", "" }, { SYS_AUDIO_OPEN, "audio_open", "E" },
    { SYS_AUDIO_CONTROL, "audio_control", "fnn" }, { SYS_CHANNEL_APP, "channel_app", "CKs" },
    { SYS_PTRACE, "ptrace", "TVWDs" },
    { SYS_LOG_WRITE, "log_write", "L" }, { SYS_LOG_READ, "log_read", "Q" },
};
#define CALL_COUNT ((int)(sizeof(calls) / sizeof(calls[0])))

/* fuzz SECONDS SEED FIRST LAST: only calls FIRST to LAST, to find which
   one a failure comes from. */
static long only_first = 0, only_last = SYS_COUNT - 1;

/* Calls left out: they would end the child before it fuzzes (exit),
   multiply it (fork), or replace it (execve, which each child ends with).
   Everything else is fair. */
static bool skipped(long n) {
    return n == SYS_EXIT || n == SYS_THREAD_EXIT || n == SYS_FORK || n == SYS_EXECVE ||
           n < only_first || n > only_last;
}

/* What the children tell their parent: shared memory, which a child's own
   wild calls can unmap but hardly write to by accident. */
struct record {
    long number, argument[6], result;
};
struct shared {
    uint32_t made[SYS_COUNT], worked[SYS_COUNT];
    uint32_t next[THREADS];                     /* where each thread's next record goes */
    struct record last[THREADS][LAST_CALLS];
    char wrong[128];                            /* what was wrong with the last one */
};
static struct shared *shared;

/* ---- Random values ---- */

/* One of these per thread. */
struct fuzzer {
    uint64_t state;
    int index;
};

static uint64_t next(struct fuzzer *f) {        /* xorshift64* */
    f->state ^= f->state >> 12;
    f->state ^= f->state << 25;
    f->state ^= f->state >> 27;
    return f->state * 0x2545F4914F6CDD1Dull;
}

static uint64_t below(struct fuzzer *f, uint64_t limit) {
    return (next(f) >> 16) % limit;
}

#define KERNEL_HALF 0xFFFF800000000000ull
#define PRETEND     0xBADull                    /* how our own kernel addresses end */

/* Is this an address in the kernel that fuzz did not make up? Small
   negative numbers are not, nor is a -1 of 32 bits beside another number:
   the last 4 GiB have only the kernel's own code and data, in their upper
   half. */
static bool is_kernel_address(uint64_t value) {
    if (value >= 0xFFFFFFFF00000000ull && value < 0xFFFFFFFF80000000ull) return false;
    return value >= KERNEL_HALF && value < 0xFFFFFFFFFFFF0000ull && (value & 0xFFF) != PRETEND;
}

/* Any 64 bits, but nothing that is_kernel_address would take for the
   kernel's own when it comes back. */
static uint64_t anything(struct fuzzer *f) {
    uint64_t value = next(f);
    return is_kernel_address(value) ? value >> 1 : value;
}

static uint8_t *buffer;                         /* BUFFER_SIZE bytes, and nothing mapped after them */
static uint8_t *arena;
static const char *paths[] = {
    "/tmp/fuzz/a", "/tmp/fuzz/b", "/tmp/fuzz/dir", "/tmp/fuzz", "/tmp/fuzz/dir/x", "/",
    "/bin/true", "/etc/shadow", "/etc/passwd", "/proc/self", "/dev/null", "", ".", "..",
    "/tmp/fuzz/../../../etc", "/nonexistent/x", "/tmp/fuzz/link", "/dev/zero", "/proc", "/proc/meminfo",
    "/proc/self/status", "/tmp/fuzz/socket", "a", "dir/y", "/tmp", "/bin",
};
static const char *names[] = { "/fuzz0", "/fuzz1", "/fuzz2", "/fuzz3", "tmpfs", "" };
#define PICK(f, array) ((array)[below(f, sizeof(array) / sizeof((array)[0]))])

/* Another program, which the child debugs: a copy of it, at the same addresses. */
static pid_t victim;

static const int trace_requests[] = {
    PTRACE_CONT, PTRACE_SINGLESTEP, PTRACE_GETREGS, PTRACE_SETREGS, PTRACE_ATTACH, PTRACE_READ, PTRACE_WRITE,
    PTRACE_BREAK, PTRACE_UNBREAK, PTRACE_EVENT, PTRACE_INTERRUPT, PTRACE_INTERRUPT, PTRACE_THREADS, PTRACE_MAP, 99,
};

static char deep_path[2 * PATH_MAX];            /* one that is just short enough, or not */

/* One argument: some kind of value a careless or hostile program might pass. */
static long argument(struct fuzzer *f) {
    uint64_t r = next(f);
    switch (r % 14) {
    case 0: return 0;
    case 1: return (long)(r >> 8) % 64;                         /* small numbers, flags, fds */
    case 2: return -1;
    case 3: return (long)anything(f);
    case 4: return (long)(buffer + (r >> 8) % BUFFER_SIZE);     /* inside a real buffer */
    case 5: return (long)(buffer + BUFFER_SIZE - (r >> 8) % 16);/* running off its end */
    case 6: return (long)((0xFFFFFFFF80000000ull + ((r >> 8) & 0x3FFFF000)) | PRETEND);     /* kernel code */
    case 7: return (long)((KERNEL_HALF + ((r >> 8) & 0xFFFFFFF000ull)) | PRETEND);          /* kernel memory */
    case 8: return (long)(0x0000800000000000ull - ((r >> 8) % 8192));   /* the top of user space */
    case 9: return (long)INOS_VDATA_ADDRESS;
    case 10: return (long)PICK(f, paths);
    case 11: return (long)(4096ull << ((r >> 8) % 20));         /* sizes */
    case 12: return (long)(1ull << ((r >> 8) % 64));            /* single bits */
    default: return (long)((r >> 8) % 4096) - 2048;             /* small, either sign */
    }
}

/* ---- Arguments that fit ---- */

/* What a new thread runs. Its stack may be gone already, so it uses none. */
void end_thread(void);
__asm__ (".text\n"
         "end_thread:\n"
         "    mov $61, %eax\n"
         "    syscall\n"
         "    jmp end_thread\n");
_Static_assert(SYS_THREAD_EXIT == 61, "end_thread has the number in it");

/* The signal handler. Sometimes it changes one word of the frame that
   sigreturn takes everything back from: the registers, the flags, the
   segments, or the FPU's state. */
static struct fuzzer scribbler;
static volatile bool scribbled;                 /* then results mean nothing any more */
static void handler(int sig) {
    (void)sig;
    if (scribbler.state == 0 || below(&scribbler, 128) != 0) return;
    scribbled = true;
    uint64_t *frame = (uint64_t *)__builtin_frame_address(0) + 2;       /* past rbp and the return address */
    frame[below(&scribbler, 40)] = (uint64_t)argument(&scribbler);
}

/* Room in the buffer for `size` bytes: often so that the last one is the
   last before the hole, or that the end is in it. */
static uint8_t *place(struct fuzzer *f, uint64_t size) {
    switch (below(f, 8)) {
    case 0: return buffer + BUFFER_SIZE - size;
    case 1: return buffer + BUFFER_SIZE - below(f, size + 1);
    case 2: return buffer + below(f, BUFFER_SIZE - size);       /* not aligned */
    default: return buffer + (below(f, BUFFER_SIZE - size) & ~7ull);
    }
}

static void put(uint8_t *to, const void *from, uint64_t size) {
    uint64_t room = (uint64_t)(buffer + BUFFER_SIZE - to);
    memcpy(to, from, size < room ? size : room);
}

/* The descriptors that open_everything gave the kinds that few calls take. */
static int network[4], channels[3], unix_sockets[6];

#define FILL 128                                /* bytes of the buffer that a call gets fresh */

static long shaped(struct fuzzer *f, char kind) {
    static const int open_flags[] = { O_RDONLY, O_RDWR, O_WRONLY, O_CREAT | O_RDWR, O_CREAT | O_EXCL | O_RDWR,
                                      O_CREAT | O_TRUNC | O_RDWR, O_DIRECTORY, O_APPEND | O_WRONLY };
    static const int map_flags[] = { MAP_PRIVATE | MAP_ANONYMOUS, MAP_SHARED | MAP_ANONYMOUS, MAP_SHARED,
                                     MAP_PRIVATE };
    static const int requests[] = { TCGETS, TCSETS, TCSETSW, TCSETSF, TIOCSCTTY, TIOCGWINSZ, TIOCSWINSZ };
    static const int commands[] = { F_DUPFD, F_GETFD, F_SETFD, F_GETFL, F_SETFL, F_ADD_SEALS, F_GET_SEALS };
    static const int operations[] = { FUTEX_WAIT, FUTEX_WAKE, FUTEX_WAIT_PRIVATE, FUTEX_WAKE_PRIVATE };
    static const int types[] = { 1, 2, SOCK_SEQPACKET };
    static const int signals[] = { SIGUSR1, SIGUSR2, SIGCHLD, SIGCONT, SIGWINCH, SIGPIPE, SIGALRM, SIGHUP };
    static const uint32_t machines[] = { 0x7F000001, 0x0A00020F, 0x0A000202, 0, 0xFFFFFFFF };

    switch (kind) {
    case 'f': return (long)below(f, 44);
    case 'N': return below(f, 4) ? PICK(f, network) : (long)below(f, 44);
    case 'C': return below(f, 4) ? PICK(f, channels) : (long)below(f, 44);
    case 'U': return below(f, 4) ? PICK(f, unix_sockets) : (long)below(f, 44);
    case 'I': return PICK(f, machines);
    case 'B': return (long)(below(f, 4) ? "/tmp/fuzz/socket" : PICK(f, paths));
    case 'p': return below(f, 24) == 0 ? (long)deep_path : (long)PICK(f, paths);
    case 'z': return (long)PICK(f, names);
    case 'i': case 'o': case 'K': {
        uint8_t *at = place(f, FILL);
        if (kind == 'i') {
            uint64_t words[FILL / 8];
            for (int i = 0; i < FILL / 8; i++) {
                words[i] = below(f, 2) ? below(f, 64) : (uint64_t)argument(f);
            }
            put(at, words, FILL);
        } else if (kind == 'K') {
            uint8_t zeros[FILL] = { 0 };
            put(at, zeros, FILL);
        }
        return (long)at;
    }
    case 's': case 'r': return below(f, 4) == 0 ? (long)(PAGE << below(f, 6)) : (long)below(f, 300);
    case 'l': return below(f, 2) ? (long)(PAGE * below(f, 8)) : (long)below(f, 100000);
    case 'm': return (long)(arena + PAGE * below(f, ARENA_PAGES));
    case 'n': return (long)below(f, 8);
    case 'g': return (long)below(f, 0x1000);
    case 'O': return PICK(f, open_flags) | (below(f, 4) ? O_NONBLOCK : 0) | (below(f, 2) ? O_CLOEXEC : 0);
    case 'P': return (long)below(f, 8);
    case 'M': return PICK(f, map_flags) | (below(f, 4) == 0 ? MAP_POPULATE : 0) | (below(f, 2) ? MAP_FIXED : 0);
    case 'd': return below(f, 2) ? 0 : (long)getpid() * (below(f, 8) ? 1 : -1);
    case 'u': return below(f, 2) ? NOBODY : (long)below(f, 3) - 1;
    case 'S': return PICK(f, signals);
    case 'w': return (long)below(f, 5);
    case 'c': return PICK(f, requests);
    case 'F': return PICK(f, commands);
    case 'x': return PICK(f, operations);
    case 'y': return PICK(f, types) | (below(f, 4) ? SOCK_NONBLOCK : 0);
    case 'A': return sizeof(int);
    case 'e': return (long)end_thread;
    case 't': {
        struct timespec ts = { 0, (long)below(f, 1000000) };
        uint8_t *at = place(f, sizeof(ts));
        put(at, &ts, sizeof(ts));
        return (long)at;
    }
    case 'H': return WNOHANG | (long)below(f, 8);
    case 'T': return PICK(f, trace_requests);
    case 'V': return below(f, 16) ? victim : (long)below(f, 3) - 1;
    case 'W': return below(f, 3) == 0 ? (long)&usleep + (long)below(f, 256) :
                     below(f, 2) ? (long)(buffer + below(f, BUFFER_SIZE)) : argument(f);
    case 'D': {
        /* A signal, or a structure, which begins with its size. */
        static const uint32_t sizes[] = { sizeof(struct ptrace_regs), sizeof(struct ptrace_event),
                                          sizeof(struct ptrace_map) };
        if (below(f, 2)) return PICK(f, signals);
        uint8_t *at = place(f, FILL);
        uint32_t size = below(f, 8) ? PICK(f, sizes) : (uint32_t)below(f, 5000);
        put(at, &size, sizeof(size));
        return (long)at;
    }
    case 'a': {
        struct net_address to;
        memset(&to, 0, sizeof(to));
        to.ip = PICK(f, machines);
        to.port = (uint16_t)below(f, 5);
        if (below(f, 4) == 0) {
            to.family = NET_IPV6;
            to.ip6[15] = 1;
        }
        uint8_t *at = place(f, sizeof(to));
        put(at, &to, sizeof(to));
        return (long)at;
    }
    case 'v': {
        struct pollfd fds[8];
        for (int i = 0; i < 8; i++) {
            fds[i].fd = (int)below(f, 44) - 1;
            fds[i].events = (short)below(f, 64);
            fds[i].revents = 0;
        }
        uint8_t *at = place(f, sizeof(fds));
        put(at, fds, sizeof(fds));
        return (long)at;
    }
    case 'h': {
        void __signal_restorer(void);
        struct inos_sigaction act = { (uint64_t)handler, below(f, 4) ? 0 : next(f),
                                      below(f, 4) ? 0 : next(f) & 0xFFFFFFFF, (uint64_t)__signal_restorer };
        if (below(f, 4) == 0) act.handler = (uint64_t)(below(f, 16) ? SIG_IGN : SIG_DFL);   /* the default would end us soon */
        uint8_t *at = place(f, sizeof(act));
        put(at, &act, sizeof(act));
        return (long)at;
    }
    case 'k': {
        struct inos_stack ss = { (uint64_t)(arena + PAGE * below(f, ARENA_PAGES)), (int)below(f, 4) == 0 ? SS_DISABLE : 0,
                                 0, PAGE * below(f, 8) };
        uint8_t *at = place(f, sizeof(ss));
        put(at, &ss, sizeof(ss));
        return (long)at;
    }
    case 'E': {
        static const uint32_t rates[] = { 48000, 44100, 4000, 192000, 0, UINT32_MAX };
        struct audio_format a = { .size = below(f, 8) ? sizeof(a) : (uint32_t)below(f, PAGE + 2),
                                  .direction = 1 + (uint32_t)below(f, 2) + (below(f, 16) == 0 ? 7 : 0),
                                  .rate = PICK(f, rates), .channels = (uint32_t)below(f, 4) };
        uint8_t *at = place(f, sizeof(a));
        put(at, &a, sizeof(a));
        return (long)at;
    }
    case 'j': {
        static const uint32_t sizes[] = { sizeof(struct sched_attr), 0, 31, 40, PAGE, PAGE + 1 };
        static const uint32_t policies[] = { SCHED_NORMAL, SCHED_IDLE, SCHED_DEADLINE, 1 };
        struct sched_attr a = { .size = below(f, 2) ? sizes[0] : PICK(f, sizes), .policy = PICK(f, policies),
                                .nice = (int)below(f, 24) - 12 };
        if (below(f, 2)) {
            a.runtime_ns = below(f, 8) ? 1000000 : next(f);
            a.period_ns = below(f, 8) ? 10000000 : next(f);
        }
        uint8_t *at = place(f, sizeof(a));
        put(at, &a, sizeof(a));
        return (long)at;
    }
    case 'L': {
        static const char calm[LOG_TEXT_MAX] = "fuzz said this";
        static const uint32_t lengths[] = { 5, 0, LOG_TEXT_MAX, LOG_TEXT_MAX + 1, UINT32_MAX };
        struct log_message m = { .size = below(f, 8) ? sizeof(m) : (uint32_t)below(f, PAGE + 2), .level = (uint32_t)below(f, 5),
                                 .flags = (uint32_t)below(f, 4), .length = below(f, 2) ? lengths[0] : PICK(f, lengths),
                                 .topic = below(f, 2) ? (uint64_t)"fuzz" : 0, .text = (uint64_t)calm };
        /* Any text at all, but not where it would be shown on the console. */
        if (m.level < LOG_WARNING && below(f, 2)) m.text = (uint64_t)place(f, LOG_TEXT_MAX);
        if (below(f, 8) == 0) m.topic = next(f);
        uint8_t *at = place(f, sizeof(m));
        put(at, &m, sizeof(m));
        return (long)at;
    }
    case 'Q': {
        static const uint32_t rooms[] = { LOG_RECORD_MAX, 0, LOG_RECORD_MAX - 1, PAGE, UINT32_MAX };
        struct log_query q = { .size = below(f, 8) ? sizeof(q) : (uint32_t)below(f, PAGE + 2), .room = PICK(f, rooms),
                               .from = below(f, 2) ? 1 : next(f), .level = (uint32_t)below(f, 5) };
        q.buffer = below(f, 8) ? (uint64_t)place(f, q.room < PAGE ? q.room : PAGE) : next(f);
        uint8_t *at = place(f, sizeof(q));
        put(at, &q, sizeof(q));
        return (long)at;
    }
    case 'q': {
        struct spawn_request r = { "/bin/true", below(f, 2) ? PICK(f, paths) : NULL,
                                   { (int)below(f, 44) - 1, (int)below(f, 44) - 1, -1 }, (int)below(f, 24) - 12 };
        uint8_t *at = place(f, sizeof(r));
        put(at, &r, sizeof(r));
        return (long)at;
    }
    }
    return argument(f);
}

/* ---- Making calls, and looking at what came back ---- */

/* Something is wrong with the call this thread made last: end the child,
   so that the parent shows it. */
#define WRONG_EXIT 102
static void wrong(const char *what, uint64_t value) {
    if (scribbled) return;
    snprintf(shared->wrong, sizeof(shared->wrong), "%s (0x%lx)", what, (unsigned long)value);
    _exit(WRONG_EXIT);
}

static long make_call(struct fuzzer *f, long number, const long *a) {
    if (number == SYS_PTRACE && a[0] == PTRACE_TRACEME) return -EINVAL;     /* our parent is no debugger */
    struct record *r = &shared->last[f->index][shared->next[f->index]++ % LAST_CALLS];
    r->number = number;
    memcpy(r->argument, a, sizeof(r->argument));
    r->result = 1;                              /* not back yet, if it stays so */
    long result = __syscall6(number, a[0], a[1], a[2], a[3], a[4], a[5]);
    r->result = result;
    if (number < 0 || number >= SYS_COUNT || number == SYS_SIGRETURN) return result;
    __atomic_add_fetch(&shared->made[number], 1, __ATOMIC_RELAXED);
    if (result >= 0) __atomic_add_fetch(&shared->worked[number], 1, __ATOMIC_RELAXED);
    /* A result is 0 or more, or an error that has a name. */
    else if (strcmp(strerror((int)-result), "Unknown error") == 0 || result < -4095) {
        wrong("the result is no error that exists", (uint64_t)result);
    }
    return result;
}

/* Look for the kernel's addresses in what it put at `at`. */
static void look(const uint8_t *at) {
    for (int i = 0; i + 8 <= FILL && at + i + 8 <= buffer + BUFFER_SIZE; i += 4) {
        uint64_t value;
        memcpy(&value, at + i, sizeof(value));
        /* Across two counters: the high half of one, which is small, and the low
           half of the next, which may be anything (syscall_stats' times). */
        if (i % 8 != 0 && (uint32_t)value < 1024) continue;
        if (is_kernel_address(value)) wrong("the kernel gave away an address", value);
    }
}

/* The names that getdents gave are ours: an earlier call may have made a folder called
   "\xFF\xFF\xFF\xFF\xFF", which behind its d_type looks like an address. What is around
   them, also after the '\0', is the kernel's. */
static void cover_names(uint8_t *at, long length) {
    for (long done = 0; done + (long)offsetof(struct inos_dirent, d_name) < length; ) {
        struct inos_dirent *e = (struct inos_dirent *)(at + done);
        uint16_t size;
        memcpy(&size, &e->d_reclen, sizeof(size));      /* `at` may be any address */
        if (size <= offsetof(struct inos_dirent, d_name) || size > length - done) return;
        for (size_t i = 0; i < size - offsetof(struct inos_dirent, d_name) && e->d_name[i]; i++) e->d_name[i] = 'n';
        done += size;
    }
}

/* Not one of those that spoil the child, or its turn has come. */
static bool fair(struct fuzzer *f, const struct call *c) {
    if (only_first == only_last || c->arguments[0] != '!') return true;
    return below(f, c->arguments[1] == '!' ? 256 : 32) == 0;
}

static void random_call(struct fuzzer *f) {
    long n;
    do n = (long)below(f, SYS_COUNT);
    while (skipped(n) || (n == SYS_SIGRETURN && only_first != only_last && below(f, 256) != 0));
    long a[6];
    for (int i = 0; i < 6; i++) a[i] = argument(f);
    make_call(f, n, a);
}

static void shaped_call(struct fuzzer *f, bool alone) {
    const struct call *c;
    do c = &calls[below(f, CALL_COUNT)];
    while (skipped(c->number) || !fair(f, c));
    const char *kinds = c->arguments + strspn(c->arguments, "!");
    long a[6];
    const uint8_t *filled[6];
    int fills = 0;
    for (int i = 0; i < 6; i++) {
        if (*kinds == '\0') {
            a[i] = 0;
        } else if (below(f, *kinds == 'r' ? 16 * WRONG_ARGUMENT : WRONG_ARGUMENT) == 0) {
            a[i] = argument(f);
        } else {
            a[i] = shaped(f, *kinds);
            if (*kinds == 'K') filled[fills++] = (const uint8_t *)a[i];
        }
        if (*kinds) kinds++;
    }
    long result = make_call(f, c->number, a);
    /* With other threads about, what is there may be from another call. And
       where two places overlap, it is only the kernel's if both are. */
    if (alone && result > 0 && fills == 1 && c->number == SYS_GETDENTS) cover_names((uint8_t *)filled[0], result);
    if (alone && result >= 0) for (int i = 0; i < fills; i++) look(filled[i]);
}

/* ---- A child ---- */

/* An open file of every kind, as descriptors 3 and up. Most do not wait, or
   the child would be stuck soon. */
static void open_everything(struct fuzzer *f) {
    int two[2];
    long here = (long)two;
#define RAW(n, a, b, c) __syscall6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
    mkdir("/tmp/fuzz/dir", 0777);
    open("/tmp/fuzz/a", O_CREAT | O_RDWR, 0666);
    open("/tmp/fuzz/b", O_CREAT | O_RDWR | O_APPEND, 0666);
    open("/tmp/fuzz/dir", O_RDONLY | O_DIRECTORY);
    open("/etc/passwd", O_RDONLY);
    open("/proc/meminfo", O_RDONLY);
    open("/dev/zero", O_RDWR);
    pipe2(two, O_NONBLOCK);
    RAW(SYS_EVENTFD, below(f, 3), O_NONBLOCK, 0);
    RAW(SYS_OPENPTY, here, 0, 0);
    RAW(SYS_SOCKETPAIR, SOCK_STREAM | SOCK_NONBLOCK, here, 0);
    memcpy(&unix_sockets[0], two, sizeof(two));
    RAW(SYS_SOCKETPAIR, SOCK_DGRAM | SOCK_NONBLOCK, here, 0);
    memcpy(&unix_sockets[2], two, sizeof(two));
    unix_sockets[4] = (int)RAW(SYS_UNIX_SOCKET, SOCK_STREAM | SOCK_NONBLOCK, 0, 0);
    RAW(SYS_UNIX_BIND, unix_sockets[4], "/tmp/fuzz/socket", 0);
    RAW(SYS_UNIX_LISTEN, unix_sockets[4], 4, 0);
    unix_sockets[5] = (int)RAW(SYS_UNIX_SOCKET, SOCK_STREAM | SOCK_NONBLOCK, 0, 0);
    long shm = RAW(SYS_SHM_OPEN, "/fuzz0", O_CREAT | O_RDWR, 0666);
    RAW(SYS_FTRUNCATE, shm, 4 * PAGE, 0);
    channels[0] = (int)RAW(SYS_CHANNEL_LISTEN, "/fuzz1", 0, 0);
    channels[1] = (int)RAW(SYS_CHANNEL_CONNECT, "/fuzz1", 0, 0);
    channels[2] = (int)RAW(SYS_CHANNEL_ACCEPT, channels[0], 0, 0);
    for (int i = 0; i < 4; i++) {
        network[i] = (int)RAW(SYS_SOCKET, i < 2 ? SOCKET_UDP : SOCKET_TCP, 0, 0);
        if (i < 3) RAW(SYS_BIND, network[i], 1 + below(f, 4), 0);
    }
    RAW(SYS_LISTEN, network[2], 4, 0);
    for (uint32_t way = AUDIO_PLAY; way <= AUDIO_RECORD; way++) {
        struct audio_format format = { sizeof(format), way, 48000, 2 };
        RAW(SYS_AUDIO_OPEN, &format, 0, 0);
    }
    RAW(SYS_DEVICE_WATCH, 0, 0, 0);
#undef RAW
    for (int fd = 3; fd < 44; fd++) {
        int flags = fcntl(fd, F_GETFL);
        if (flags >= 0 && below(f, 16) != 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

/* A thread beside the first one. It also wakes that one from what it waits
   for, with a signal. */
static void *beside(void *arg) {
    struct fuzzer *f = arg;
    for (int i = 0; i < CALLS_PER_CHILD; i++) {
        shaped_call(f, false);
        if (i % 64 == 0) kill(getpid(), SIGUSR1);
    }
    return NULL;
}

static void *waits(void *arg) {
    for (;;) pause();
    return arg;
}

/* What there is to debug: it changes its memory and its threads all the time. */
static void be_victim(void) {
    if (ptrace(PTRACE_TRACEME, 0, 0, 0, 0) < 0) _exit(1);       /* so it ends when the child does */
    pthread_t thread;
    pthread_create(&thread, NULL, waits, NULL);
    for (int i = 0; ; i++) {
        arena[PAGE * (i % ARENA_PAGES)]++;
        if (i % 50 == 0) munmap(mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), 3 * PAGE);
        if (i % 20 == 0) usleep(100);
    }
}

/* The child: be nobody, then make the calls. */
static void fuzz_child(uint64_t seed) {
    int null = open("/dev/null", O_RDWR);
    if (null >= 0) {
        dup2(null, 0);
        dup2(null, 1);
        dup2(null, 2);
        if (null > 2) close(null);
    }
    if (chdir("/tmp/fuzz") != 0 || setgid(NOBODY) != 0 || setuid(NOBODY) != 0) _exit(100);
    static struct fuzzer f[THREADS];
    for (int i = 0; i < THREADS; i++) {
        f[i].index = i;
        f[i].state = (seed + 1) * 0x9E3779B97F4A7C15ull + (uint64_t)i * 0x100000001B3ull;
        if (f[i].state == 0) f[i].state = 1;
    }
    buffer = mmap(NULL, BUFFER_SIZE + PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    arena = mmap(NULL, (ARENA_PAGES + ARENA_SPARE) * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buffer == MAP_FAILED || arena == MAP_FAILED) _exit(101);
    munmap(buffer + BUFFER_SIZE, PAGE);
    size_t depth = PATH_MAX - 2 + below(&f[0], 4);
    for (size_t i = 0; i < depth; i++) deep_path[i] = i % 2 ? 'd' : '/';

    static const int caught[] = { SIGUSR1, SIGUSR2, SIGPIPE, SIGALRM, SIGHUP };
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); i++) {
        struct sigaction act;
        memset(&act, 0, sizeof(act));
        act.sa_handler = handler;               /* no SA_RESTART: it ends a wait */
        sigaction(caught[i], &act, NULL);
    }
    scribbler.state = f[0].state ^ 0x5555;
    victim = fork();
    if (victim == 0) be_victim();

    if (seed % 4 == 0) {
        for (int i = 0; i < CALLS_PER_CHILD; i++) {
            if (i % 64 == 0) {                  /* fresh junk for calls that read structures */
                for (int j = 0; j < BUFFER_SIZE / 8; j++) ((uint64_t *)buffer)[j] = anything(&f[0]);
            }
            random_call(&f[0]);
        }
        _exit(0);
    }
    open_everything(&f[0]);
    bool alone = seed % 4 != 3;
    pthread_t thread;
    if (!alone) for (int i = 1; i < THREADS; i++) pthread_create(&thread, NULL, beside, &f[i]);
    for (int i = 0; i < CALLS_PER_CHILD; i++) shaped_call(&f[0], alone);
    /* And last an execve, which only comes back if it fails. */
    char *arguments[] = { "true", (char *)argument(&f[0]), NULL };
    if (!skipped(SYS_GETPID)) {
        long a[6] = { (long)"/bin/true", (long)arguments, below(&f[0], 2) ? argument(&f[0]) : (long)environ, 0, 0, 0 };
        make_call(&f[0], SYS_EXECVE, a);
    }
    _exit(0);
}

/* ---- The parent ---- */

/* Delete what the children made in `dir`: files in /tmp are memory,
   and must not count as lost. */
static void clean(const char *dir) {
    DIR *d = opendir(dir);
    if (d == NULL) return;
    struct dirent *e;
    char path[512];
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            clean(path);
            rmdir(path);
        } else {
            unlink(path);
        }
    }
    closedir(d);
}

static void clean_up(void) {
    clean("/tmp/fuzz");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) shm_unlink(names[i]);
}

/* The sum of the numbers after `first` and `second` in a file of /proc. */
static long numbers_in(const char *path, const char *first, const char *second) {
    FILE *f = fopen(path, "r");
    if (f == NULL) return -1;
    char line[128];
    long total = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, first, strlen(first)) == 0) total += atol(line + strlen(first));
        else if (second && strncmp(line, second, strlen(second)) == 0) total += atol(line + strlen(second));
    }
    fclose(f);
    return total;
}

/* MemFree plus the CPUs' page caches, in KiB. */
static long free_kb(void) {
    return numbers_in("/proc/meminfo", "MemFree:", "PageCaches:");
}

static long kernel_faults(void) {
    return numbers_in("/proc/stat", "kernel_faults", NULL);
}

static const char *name_of(long number) {
    for (int i = 0; i < CALL_COUNT; i++) if (calls[i].number == number) return calls[i].name;
    return number == SYS_EXECVE ? "execve" : "?";
}

static void show_last_calls(void) {
    for (int t = 0; t < THREADS; t++) {
        uint32_t count = shared->next[t];
        for (uint32_t i = count > LAST_CALLS ? count - LAST_CALLS : 0; i < count; i++) {
            const struct record *r = &shared->last[t][i % LAST_CALLS];
            printf("  thread %d: %s(0x%lx, 0x%lx, 0x%lx, 0x%lx, 0x%lx, 0x%lx) = %ld\n", t, name_of(r->number),
                   (unsigned long)r->argument[0], (unsigned long)r->argument[1], (unsigned long)r->argument[2],
                   (unsigned long)r->argument[3], (unsigned long)r->argument[4], (unsigned long)r->argument[5],
                   r->result);
        }
    }
}

struct totals {
    int crashed, killed, failed;
};

static void fail(struct totals *t, uint64_t seed, const char *why) {
    t->failed++;
    printf("fuzz: FAILED at seed %lu: %s\n", (unsigned long)seed, why);
    show_last_calls();
}

/* Wait for a child for so many ms. False if it is still there. One that makes
   no more calls gets a signal, which most calls stop waiting for. */
static bool wait_for(pid_t pid, int *status, int ms) {
    uint32_t calls_then = 0;
    for (int waited = 0; waitpid(pid, status, WNOHANG) == 0; waited += 5) {
        if (waited >= ms) return false;
        usleep(5000);
        uint32_t calls_now = shared->next[0];
        if (waited % 20 == 0) {
            if (calls_now == calls_then && calls_now > 0) kill(pid, SIGUSR1);
            calls_then = calls_now;
        }
    }
    return true;
}

/* Run children for `seconds`, from `seed` on. */
static void run(int seconds, uint64_t *seed, struct totals *t) {
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    long said = 0, faults = kernel_faults();
    do {
        memset(shared->next, 0, sizeof(shared->next));
        shared->wrong[0] = '\0';
        pid_t pid = fork();
        if (pid < 0) {
            sleep(1);
            clock_gettime(CLOCK_MONOTONIC, &now);
            continue;
        }
        if (pid == 0) fuzz_child(*seed);
        int status = 0;
        if (!wait_for(pid, &status, CHILD_TIME_MS)) {
            kill(pid, SIGKILL);
            t->killed++;
            if (!wait_for(pid, &status, KILL_TIME_MS)) fail(t, *seed, "SIGKILL does not end the child: a call is stuck");
        }
        if (WIFSIGNALED(status) && WTERMSIG(status) != SIGKILL) t->crashed++;
        if (WIFEXITED(status) && WEXITSTATUS(status) == WRONG_EXIT && shared->wrong[0]) fail(t, *seed, shared->wrong);
        long faults_now = kernel_faults();
        if (faults_now != faults) fail(t, *seed, "a fault in the kernel (its messages are above)");
        faults = faults_now;
        (*seed)++;
        clock_gettime(CLOCK_MONOTONIC, &now);
        /* If the machine stops, this says where to look. */
        if (now.tv_sec - start.tv_sec >= said + 5) {
            said = now.tv_sec - start.tv_sec;
            printf("fuzz: at seed %lu\n", (unsigned long)*seed);
        }
    } while (now.tv_sec - start.tv_sec < seconds && t->failed < 5);
}

/* How much of the kernel the calls reached. */
static void show_coverage(void) {
    long made = 0, worked = 0;
    int reached = 0, tried = 0;
    for (int i = 0; i < CALL_COUNT; i++) {
        int n = calls[i].number;
        made += shared->made[n];
        worked += shared->worked[n];
        tried += shared->made[n] != 0;
        reached += shared->worked[n] != 0;
    }
    printf("fuzz: %ld calls, %ld of them worked; %d of the %d system calls tried worked at least once\n",
           made, worked, reached, tried);
    if (reached == tried) return;
    printf("fuzz: these never did:");
    for (int i = 0; i < CALL_COUNT; i++) {
        int n = calls[i].number;
        if (shared->made[n] && !shared->worked[n]) printf(" %s", calls[i].name);
    }
    printf("\n");
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 10;
    uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 0;
    if (seed == 0) {
        getrandom(&seed, sizeof(seed), 0);
        seed >>= 16;                            /* shorter to type */
    }
    if (seconds < 1) seconds = 1;
    if (argc > 4) {
        only_first = atol(argv[3]);
        only_last = atol(argv[4]);
        bool any = false;
        for (int i = 0; i < CALL_COUNT; i++) any = any || !skipped(calls[i].number);
        if (only_first < 0 || only_last >= SYS_COUNT || !any) {
            fprintf(stderr, "fuzz: there is no call to make from FIRST to LAST (0 to %d)\n", SYS_COUNT - 1);
            return 2;
        }
    }
    if (geteuid() != 0) {
        fprintf(stderr, "fuzz: run it as root (its children become nobody)\n");
        return 1;
    }
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) {
        fprintf(stderr, "fuzz: no memory\n");
        return 1;
    }
    uint64_t first = seed;
    mkdir("/tmp/fuzz", 0777);
    chmod("/tmp/fuzz", 0777);
    printf("fuzz: %d seconds of random system calls as nobody, seed %lu\n", seconds, (unsigned long)seed);

    /* A short round first: caches and tables the kernel fills once (and
       keeps) should not count as a leak. */
    struct totals t = { 0, 0, 0 };
    run(1, &seed, &t);
    sleep(1);
    clean_up();
    long before = free_kb();
    run(seconds, &seed, &t);
    sleep(1);                                   /* let the reaper free the last children */
    clean_up();
    long after = free_kb();
    long lost = before - after;
    show_coverage();
    printf("fuzz: %lu children; %d crashed themselves, %d were stuck and killed\n",
           (unsigned long)(seed - first), t.crashed, t.killed);
    printf("fuzz: free memory %ld KiB before, %ld KiB after (%+ld KiB)\n", before, after, -lost);
    bool leaked = lost >= LEAK_LIMIT_KB;
    if (leaked) printf("fuzz: FAILED: memory was lost\n");
    bool ok = !leaked && t.failed == 0;
    printf("fuzz: %s (seed %lu repeats this run)\n", ok ? "the kernel survived, with no leak" : "FAILED",
           (unsigned long)first);
    return ok ? 0 : 1;
}
