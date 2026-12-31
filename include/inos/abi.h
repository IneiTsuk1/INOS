/* The inos ABI: the flags and structures that system calls take and give
   back. The kernel and the C library are both built from this file, so
   they cannot disagree. Values follow Linux where a value is needed at
   all, so they look familiar; layouts are inos's own (docs/syscalls.md).
   Only fixed-size types: this must mean the same in both. */
#pragma once
#include <stdint.h>

/* The version of all this (docs/abi.md). MINOR goes up when something is
   added, which old programs do not notice; make abi does it. MAJOR goes up
   when something that programs use changes or goes: then those built for the
   old one do not start. */
#define INOS_ABI_MAJOR 1
#define INOS_ABI_MINOR 10
#define INOS_ABI_VERSION ((INOS_ABI_MAJOR << 16) | INOS_ABI_MINOR)

/* ---- open, fcntl, access, lseek -------------------------------------------- */
#define O_RDONLY     0
#define O_WRONLY     1
#define O_RDWR       2
#define O_ACCMODE    3
#define O_CREAT      0100
#define O_EXCL       0200
#define O_TRUNC      01000
#define O_APPEND     02000
#define O_NONBLOCK   04000
#define O_DIRECTORY  0200000
#define O_CLOEXEC    02000000

#define PIPE_BUF     4096       /* a write to a pipe of up to so many bytes
                                   stays together, whoever else writes to it */

#define F_DUPFD      0          /* fcntl: the lowest free descriptor >= arg */
#define F_GETFD      1          /* its descriptor flags (FD_CLOEXEC)         */
#define F_SETFD      2
#define F_GETFL      3          /* its open flags (O_ACCMODE, O_APPEND)      */
#define F_SETFL      4          /* only O_APPEND and O_NONBLOCK may change   */
#define F_ADD_SEALS  1033       /* shared memory: F_SEAL_ bits, for ever     */
#define F_GET_SEALS  1034
#define F_SEAL_SEAL   1         /* no more seals                             */
#define F_SEAL_SHRINK 2         /* it never gets smaller: whoever maps it can
                                   trust that its pages stay                 */
#define FD_CLOEXEC   1          /* closed by execve                          */

#define F_OK 0                  /* access: does it exist?                    */
#define X_OK 1
#define W_OK 2
#define R_OK 4

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* ---- stat --------------------------------------------------------------------- */
#define S_IFMT   0170000
#define S_IFSOCK 0140000
#define S_IFLNK  0120000
#define S_IFREG  0100000
#define S_IFDIR  0040000
#define S_IFCHR  0020000        /* the terminal                              */
#define S_IFIFO  0010000        /* a pipe                                    */

struct stat {
    uint64_t st_dev;            /* which file system                         */
    uint64_t st_ino;            /* the file system's own number for it       */
    uint32_t st_mode;           /* S_IF... type | permission bits            */
    uint32_t st_nlink;
    uint32_t st_uid, st_gid;
    int64_t st_size;
    int64_t st_blksize;
    int64_t st_blocks;          /* 512-byte blocks                           */
    int64_t st_atime, st_mtime, st_ctime;   /* seconds since 1970            */
};

/* getdents fills a buffer with these, one after another. d_reclen is the
   size of each record, rounded up to 8 bytes; d_name ends with '\0'. */
#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_REG     8
#define DT_LNK     10
struct inos_dirent {
    uint64_t d_ino;
    int64_t d_off;              /* the offset (entry number) of the next one */
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];              /* up to 255 bytes and the '\0'              */
};

/* ---- Memory ------------------------------------------------------------------ */
#define PROT_NONE     0
#define PROT_READ     1
#define PROT_WRITE    2
#define PROT_EXEC     4

#define MAP_SHARED    0x01      /* writes are seen by every process mapping it (anonymous only) */
#define MAP_PRIVATE   0x02      /* writes are this process's own (copy-on-write)    */
#define MAP_FIXED     0x10      /* exactly at `address`, replacing what was there   */
#define MAP_ANONYMOUS 0x20      /* zeroed memory, not a file                        */
#define MAP_POPULATE  0x8000    /* map every page now, not when touched             */
#define MAP_HUGETLB   0x40000   /* anonymous: use 2 MiB pages where they fit        */

#define MS_ASYNC      1
#define MS_INVALIDATE 2
#define MS_SYNC       4

#define MADV_NORMAL     0
#define MADV_RANDOM     1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED   3       /* map the pages now                                */
#define MADV_DONTNEED   4       /* drop the pages: private ones read back as zero, or from the file */
#define MADV_HUGEPAGE   14      /* anonymous memory: use 2 MiB pages where they fit */
#define MADV_PAGEOUT    21      /* write the private pages to swap now (if swap is on) */
#define MADV_NOHUGEPAGE 15      /* only 4 KiB pages from now on                     */

/* ---- Processes ------------------------------------------------------------ */
#define WNOHANG    1            /* waitpid: don't wait; 0 if no child has ended */
#define WUNTRACED  2            /* also report children that stopped            */
#define WCONTINUED 8            /* also report children that continued          */

/* A wait status, as POSIX encodes it (the W... macros in sys/wait.h):
   exited with code C:     C << 8
   ended by signal S:      S
   stopped by signal S:    (S << 8) | 0x7f
   continued:              0xffff */

#define PRIO_PROCESS 0
#define PRIO_PGRP    1
#define PRIO_USER    2

/* Scheduling classes (sched_setattr). The numbers are Linux's. */
#define SCHED_NORMAL   0        /* by nice value; none waits for ever                   */
#define SCHED_IDLE     5        /* only while no other thread wants the CPU             */
#define SCHED_DEADLINE 6        /* runtime_ns of CPU time in every period_ns, promised  */

struct sched_attr {
    uint32_t size;              /* sizeof(struct sched_attr): it may grow (docs/syscalls.md) */
    uint32_t policy;            /* SCHED_...                                            */
    int32_t nice;               /* -10 to 10                                            */
    uint32_t reserved;          /* 0                                                    */
    uint64_t runtime_ns;        /* for SCHED_DEADLINE, else 0                           */
    uint64_t period_ns;
};

#define RLIMIT_CPU     0        /* CPU time, in seconds          */
#define RLIMIT_FSIZE   1
#define RLIMIT_DATA    2        /* the heap (brk), in bytes      */
#define RLIMIT_STACK   3        /* the stack, in bytes           */
#define RLIMIT_CORE    4
#define RLIMIT_NOFILE  7        /* open files                    */
#define RLIMIT_AS      9
#define RLIMIT_NLIMITS 16
#define RLIM_INFINITY  0xFFFFFFFFFFFFFFFFull
struct rlimit {
    uint64_t rlim_cur, rlim_max;
};

/* ---- Signals ------------------------------------------------------------------ */
#define SIGHUP     1
#define SIGINT     2            /* Ctrl+C                                   */
#define SIGQUIT    3
#define SIGILL     4            /* an invalid instruction                   */
#define SIGTRAP    5
#define SIGABRT    6
#define SIGBUS     7
#define SIGFPE     8            /* division by zero                         */
#define SIGKILL    9            /* cannot be caught, blocked or ignored     */
#define SIGUSR1   10
#define SIGSEGV   11            /* a bad memory access                      */
#define SIGUSR2   12
#define SIGPIPE   13            /* writing to a pipe nobody reads           */
#define SIGALRM   14            /* alarm() went off                         */
#define SIGTERM   15
#define SIGCHLD   17            /* a child ended (ignored by default)       */
#define SIGCONT   18            /* go on after SIGSTOP                      */
#define SIGSTOP   19            /* stop: cannot be caught                   */
#define SIGTSTP   20            /* Ctrl+Z                                   */
#define SIGTTIN   21            /* it read the terminal from the background */
#define SIGTTOU   22            /* it changed the terminal from there       */
#define SIGURG    23
#define SIGXCPU   24            /* it used its RLIMIT_CPU                   */
#define SIGWINCH  28
#define NSIG      32            /* signals are 1 to 31                      */

#define SIG_DFL   0             /* a handler of 0: the default action       */
#define SIG_IGN   1             /* 1: ignore it                             */

#define SA_NOCLDSTOP 0x00000001 /* no SIGCHLD when a child stops            */
#define SA_ONSTACK   0x08000000 /* run the handler on the sigaltstack       */
#define SA_RESTART   0x10000000 /* a call it interrupted starts again        */
#define SA_NODEFER   0x40000000 /* don't block the signal in its handler    */
#define SA_RESETHAND 0x80000000 /* back to SIG_DFL once it has run          */

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#define SS_ONSTACK  1
#define SS_DISABLE  2
#define MINSIGSTKSZ 2048

/* What sigaction takes: the handler (or SIG_DFL, SIG_IGN), the signals
   to block while it runs (bit N-1 for signal N), SA_ flags, and the code
   the handler returns to, which must call SYS_SIGRETURN. */
struct inos_sigaction {
    uint64_t handler;
    uint64_t mask;
    uint64_t flags;
    uint64_t restorer;
};

struct inos_stack {
    uint64_t ss_sp;
    int32_t ss_flags;
    int32_t unused;
    uint64_t ss_size;
};

/* ---- Users ---------------------------------------------------------------- */
/* Each process has a real and an effective user and group id, inherited by
   fork and spawn, and checked against files' owners and modes (item 71).
   The kernel shell, and what it starts, runs as root (0); /bin/login
   changes to a user's ids. A set-user-id file runs as its owner. */
#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000

/* ---- The terminal (ioctl) ------------------------------------------------- */
/* tcgetattr and tcsetattr, as on Linux. The text console always edits a
   line at a time, and only ECHO can be switched (off for a password). A
   pseudo-terminal (openpty) also obeys ISIG, ICANON, ICRNL, OPOST, ONLCR and TOSTOP;
   its control characters are fixed. */
#define TCGETS   0x5401
#define TCSETS   0x5402
#define TCSETSW  0x5403
#define TCSETSF  0x5404
#define TIOCSCTTY  0x540E           /* our process group gets its Ctrl+C       */
#define TIOCGPGRP  0x540F           /* the group in the foreground: an int   */
#define TIOCSPGRP  0x5410           /* put another group of our session there */
#define TIOCGWINSZ 0x5413           /* how many characters fit: struct winsize */
#define TIOCSWINSZ 0x5414

struct winsize {
    uint16_t ws_row, ws_col;
    uint16_t ws_xpixel, ws_ypixel;
};

#define NCCS 19
struct termios {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_line;
    uint8_t c_cc[NCCS];
};

#define ICRNL   0000400             /* c_iflag: Enter's \r is read as \n       */
#define OPOST   0000001             /* c_oflag                                 */
#define ONLCR   0000004             /* c_oflag: \n is shown as \r\n            */
#define ISIG    0000001
#define ICANON  0000002
#define ECHO    0000010
#define ECHOE   0000020
#define ECHOK   0000040
#define ECHONL  0000100
#define TOSTOP  0000400             /* a program in the background that prints is stopped */

/* ---- Time and the system ------------------------------------------------ */
#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define TIMER_ABSTIME            1

struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct utsname {
    char sysname[65], nodename[65], release[65], version[65], machine[65];
};

struct sysinfo {
    int64_t uptime;             /* seconds since boot                        */
    uint64_t loads[3];          /* 0: inos does not keep load averages yet   */
    uint64_t totalram, freeram; /* in units of mem_unit bytes                */
    uint64_t procs;             /* threads alive                             */
    uint32_t mem_unit;
    uint32_t cpus;
};

#define GRND_NONBLOCK 1
#define GRND_RANDOM   2

#define RB_AUTOBOOT    0x01234567   /* reboot: restart                       */
#define RB_POWER_OFF   0x4321FEDC   /* switch off (ACPI)                     */
/* inos: one of those comes when the programs have ended. The screen then keeps
   a picture that says so when the desktop goes, instead of the text console. */
#define RB_SOON_OFF     0x1A05000F
#define RB_SOON_RESTART 0x1A050001
/* Sleep: every program stands still. It returns when someone has pressed a key. */
#define RB_SLEEP        0x1A050003

/* ---- inos's own calls ------------------------------------------------------ */

/* spawn: start the program at `path` (a bare name is looked for in /bin)
   with `args`, as a child. fds[i] is the parent's descriptor to give the
   child as its descriptor i, or -1 for the parent's own i. */
struct spawn_request {
    uint64_t path;              /* a pointer to the program's path      */
    uint64_t args;              /* a pointer to its arguments, or 0     */
    int32_t fds[3];
    int32_t nice;               /* its priority, -10 to 10              */
};

/* vmstat: this program's paging counters. */
struct vm_stats {
    uint64_t faults;            /* heap, stack and mmap pages it got by touching them */
    uint64_t mapped_pages;      /* pages its mmap regions have now                     */
    uint64_t free_pages;        /* free physical pages, in all                         */
    uint64_t image_pages;       /* its program's pages loaded from the file so far     */
    uint64_t cow_copies;        /* pages it copied on write after fork                 */
    uint64_t cow_reused;        /* pages it wrote after fork that nobody shared anymore */
    uint64_t huge_pages;        /* 2 MiB pages it got by touching memory               */
    uint64_t resident_pages;    /* 4 KiB pages it has mapped now, in all (2 MiB = 512)  */
    uint64_t swapped_pages;     /* its pages in swap now                               */
    uint64_t swap_ins;          /* pages it read back from swap                        */
};

/* The system log (docs/logging.md). Levels, from the least to the worst: */
#define LOG_DEBUG    0          /* only of use to who looks for a mistake        */
#define LOG_INFO     1          /* something happened, as it should              */
#define LOG_WARNING  2          /* it goes on, but somebody may want to know     */
#define LOG_ERROR    3          /* something did not work                        */

#define LOG_PRIVATE  1          /* flags: only for the program's user, and root  */
#define LOG_KERNEL   2          /* the kernel said it (log_write refuses this)   */

#define LOG_TEXT_MAX 400        /* bytes in one message                          */
#define LOG_NAME_MAX 16         /* in a program's name and a topic, with '\0'    */

/* log_write: one message. Who says it, and when, the kernel adds itself. */
struct log_message {
    uint32_t size;              /* sizeof(struct log_message): it may grow       */
    uint32_t level;             /* LOG_DEBUG to LOG_ERROR                        */
    uint32_t flags;             /* LOG_PRIVATE, or 0                             */
    uint32_t length;            /* of the text, in bytes: 1 to LOG_TEXT_MAX      */
    uint64_t topic;             /* a pointer to a short name of what it is about, or 0 */
    uint64_t text;              /* a pointer to it                               */
};

/* log_read: which messages, and where to. */
struct log_query {
    uint32_t size;              /* sizeof(struct log_query): it may grow         */
    uint32_t room;              /* bytes at `buffer`: LOG_RECORD_MAX or more     */
    uint64_t buffer;            /* gets struct log_records                       */
    uint64_t from;              /* the first number wanted; becomes where to go on */
    uint32_t level;             /* only this level and worse                     */
    uint32_t lost;              /* becomes 1 if some from `from` on are gone     */
};

/* What log_read gives: one after another, each with its text and a '\0'. */
struct log_record {
    uint32_t size;              /* from this record to the next                  */
    uint32_t text_at;           /* from this record to its text                  */
    uint64_t number;            /* 1 for the first since the start, then more    */
    int64_t time_ns;            /* CLOCK_MONOTONIC                               */
    int32_t pid;                /* the process; 0: the kernel itself             */
    uint32_t uid;               /* its user                                      */
    uint32_t level, flags;
    uint32_t length;            /* of the text                                   */
    uint32_t reserved;
    char program[LOG_NAME_MAX]; /* the process's name                            */
    char topic[LOG_NAME_MAX];   /* what it is about, or ""                       */
};
#define LOG_RECORD_MAX 512      /* no record is longer                           */

/* poll: what to wait for on each descriptor, and what happened. */
struct pollfd {
    int fd;                     /* negative: ignored (revents 0) */
    short events;
    short revents;
};
#define POLLIN    0x001         /* there is something to read (or end of file) */
#define POLLPRI   0x002
#define POLLOUT   0x004         /* a write would not wait                       */
#define POLLERR   0x008         /* the other end is gone: a write fails         */
#define POLLHUP   0x010         /* hung up: no more will come                   */
#define POLLNVAL  0x020         /* not an open descriptor                       */
typedef unsigned long nfds_t;

/* The time page (like Linux's vDSO data): one read-only page that the
   kernel maps into every program at INOS_VDATA_ADDRESS, the page just
   above the highest stack. The C library reads the clocks from it with
   rdtsc, with no system call:
       ns = tsc / tsc_per_ms * 1000000 + tsc % tsc_per_ms * 1000000 / tsc_per_ms
   is CLOCK_MONOTONIC, and that plus realtime_offset_ns is CLOCK_REALTIME.
   tsc_per_ms 0 (or a wrong magic) means: use the system call. Each field
   is one aligned 64-bit word, written whole by the kernel. What follows the
   last field that a kernel knows is 0. */
#define INOS_VDATA_ADDRESS 0x00007FFFFFFFF000ull
#define INOS_VDATA_MAGIC   0x41544144534f4e49ull       /* "INOSDATA" */
struct inos_vdata {
    uint64_t magic;
    uint64_t tsc_per_ms;        /* TSC ticks per millisecond, the same on every CPU */
    int64_t realtime_offset_ns; /* CLOCK_REALTIME - CLOCK_MONOTONIC               */
    uint64_t abi_version;       /* the kernel's INOS_ABI_VERSION; 0: it does not say */
};

/* futex operations (Linux's numbers). A word in memory mapped MAP_SHARED is one
   futex for every program that maps it. With FUTEX_PRIVATE_FLAG only the
   caller's own threads count, and the kernel need not look which it is. */
#define FUTEX_WAIT          0
#define FUTEX_WAKE          1
#define FUTEX_PRIVATE_FLAG  128
#define FUTEX_WAIT_PRIVATE  (FUTEX_WAIT | FUTEX_PRIVATE_FLAG)
#define FUTEX_WAKE_PRIVATE  (FUTEX_WAKE | FUTEX_PRIVATE_FLAG)

/* eventfd: a counter behind a descriptor. A write adds a uint64_t to it; a read
   gives it and sets it to 0, or with EFD_SEMAPHORE gives 1 and takes 1 off. */
#define EFD_SEMAPHORE 1
#define EFD_NONBLOCK  O_NONBLOCK
#define EFD_CLOEXEC   O_CLOEXEC

/* Sockets between programs on this machine (AF_UNIX). */
#define AF_UNIX        1
#define SOCK_STREAM    1        /* bytes, as in a pipe but both ways         */
#define SOCK_DGRAM     2        /* socketpair only: whole messages           */
#define SOCK_SEQPACKET 5        /* whole messages, on a connection           */
#define SOCK_NONBLOCK  O_NONBLOCK       /* or'd into the type                */
#define SOCK_CLOEXEC   O_CLOEXEC
#define SHUT_RD   0             /* shutdown: we read no more                 */
#define SHUT_WR   1             /* we write no more: the other end reads 0   */
#define SHUT_RDWR 2
#define MSG_PEEK     0x02       /* receive: leave it there                   */
#define MSG_DONTWAIT 0x40       /* as O_NONBLOCK, for this call              */
#define MSG_NOSIGNAL 0x4000     /* send: only EPIPE, no SIGPIPE              */
#define UNIX_MESSAGE_MAX 65536  /* bytes in one message                      */

/* unix_peer: who made the other end. */
struct unix_peer {
    int32_t pid;
    uint32_t uid, gid;
    uint32_t denied;            /* DENY_ bits: what it had given up */
    uint32_t caps;              /* CAP_ bits: what it had           */
};

/* syscall_stats: one of these per call number, SYS_COUNT of them. */
struct syscall_stat {
    uint64_t calls;
    uint64_t errors;
    uint64_t tsc;               /* time spent in the call, in TSC ticks */
};

/* statvfs: how full a file system is. */
struct statvfs {
    uint64_t f_bsize;           /* the size of a block, in bytes */
    uint64_t f_frsize;          /* what the next three count in: the same */
    uint64_t f_blocks;          /* all of them; 0 if it does not count (/proc) */
    uint64_t f_bfree, f_bavail; /* free ones */
    uint64_t f_flag;            /* ST_RDONLY */
    uint64_t f_namemax;
};
#define ST_RDONLY 1

/* mount_flags: without either, what is marked as inos's own may be changed, and
   other systems' disks can only be read (docs/storage.md). */
#define MOUNT_WRITE     1       /* change what is on it, whoever's it is */
#define MOUNT_READ_ONLY 2

/* disk_read and disk_write: at most this many sectors of 512 bytes at once. */
#define DISK_SECTORS_MAX 128

/* disk_crypt: an encrypted disk, opened with its key, is one more disk. Its contents
   are AES-XTS, numbered in sectors of 512 bytes from `first` on ("plain64"). It may
   grow (docs/abi.md). */
#define DISK_CRYPT_OPEN      1
#define DISK_CRYPT_CLOSE     2      /* only `name` counts */
#define DISK_CRYPT_READ_ONLY 1      /* flags: nothing on it can be changed */
struct disk_crypt {
    uint32_t size;                  /* sizeof(struct disk_crypt) */
    uint32_t action;
    char disk[16];                  /* the encrypted one, such as "nvme0p2" */
    char name[16];                  /* the open one, such as "crypt0": the kernel gives it */
    uint64_t start, sectors;        /* which part of the disk, in sectors of 512 bytes */
    uint64_t first;
    uint32_t sector_size;           /* what is encrypted in one go: 512 to 4096 bytes */
    uint32_t flags;
    uint32_t key_bytes;             /* 32 or 64 (AES-128 or AES-256, with XTS's two keys) */
    uint32_t reserved;              /* 0 */
    uint8_t key[64];
};

/* An address and port, as the socket calls take them. With family 0 it is
   an IPv4 one, in `ip`; with NET_IPV6 it is in `ip6`, in network order. */
struct net_address {
    uint32_t ip;                /* 10.0.2.15 is 0x0A00020F */
    uint16_t port;
    uint16_t family;            /* 0 or NET_IPV6 */
    uint8_t ip6[16];
};
#define NET_IPV6 6

/* setsockopt and getsockopt; every value is an int. */
#define SOL_SOCKET   1
#define SO_ERROR     4          /* get: how a connection failed (an errno), or 0 */
#define SO_BROADCAST 6          /* UDP: may send to a broadcast address     */
#define SO_TYPE      3          /* get: SOCKET_TCP or SOCKET_UDP            */
#define IPPROTO_TCP  6
#define TCP_NODELAY  1          /* send small writes at once                */

#define SHUT_RD   0             /* shutdown: we read no more (not supported alone) */
#define SHUT_WR   1             /* we write no more                         */
#define SHUT_RDWR 2

/* net_configure: how the machine gets its IPv4 address. */
struct net_setup {
    uint32_t use_dhcp;          /* 1: ask for one; the rest is not used     */
    uint32_t address, netmask;
    uint32_t gateway, dns;      /* 0: none                                  */
};
#define PING_MAX_MS 5000        /* the longest that ping waits */
#define SOCKET_TCP 1
#define SOCKET_UDP 2

/* ---- The display (display_open) and channels ---- */

struct display_info {
    uint32_t width, height;     /* in pixels, each 0x00RRGGBB in 32 bits */
    uint32_t pitch;             /* bytes from one row to the next */
    int32_t mouse_x, mouse_y;   /* where the pointer is now */
};

/* A part of its picture, for display_show, which takes so many at once. */
struct display_rect {
    int32_t x, y, width, height;
};
#define DISPLAY_SHOW_MAX 64

/* For display_draw: what the graphics card shall draw, in this order. The card keeps
   pictures of its own, each with a number that the program chooses, whose pixels are
   0xAARRGGBB (the colours not multiplied by the alpha). Their pixels go there by way of
   the display's memory, the one that mmap gives, which is no picture while the card
   draws. What a command does not use is 0. */
struct display_draw {
    uint32_t what;              /* DRAW_... */
    uint32_t picture;           /* 1 to DRAW_PICTURES */
    int32_t x, y, width, height;    /* where on the screen, all inside it */
    int32_t from_x, from_y;     /* DRAW_PICTURE: which part of it goes there */
    uint32_t from, pitch;       /* DRAW_UPLOAD: where the first pixel is in the display's memory,
                                   and how far it is to the next row: both in pixels */
    uint32_t colour;            /* 0xAARRGGBB */
    uint32_t light;             /* DRAW_GLASS */
    uint32_t radius;            /* DRAW_GLASS: of its corners */
};
#define DISPLAY_DRAW_MAX 256    /* commands in one call */
#define DRAW_PICTURES    255
#define DRAW_FORGET  1          /* every picture: the first command of a program */
#define DRAW_NEW     2          /* a picture of width x height pixels, not drawn yet */
#define DRAW_FREE    3          /* the picture is not needed any more */
#define DRAW_UPLOAD  4          /* new pixels for the part x, y, width, height of the picture */
#define DRAW_FILL    5          /* the colour, over what is there */
#define DRAW_PICTURE 6          /* the picture over what is there; its alpha times the colour's */
#define DRAW_KEEP    7          /* remember what is there now, */
#define DRAW_BACK    8          /* and draw that over it, with the colour's alpha */
#define DRAW_GLASS   9          /* blur what is there, and put `colour` over it, then `light`, which
                                   fades from the top to the middle. Some of it may be off the screen */
#define DRAW_SHOW    10         /* the monitor shows this part from now on. The last commands: all of
                                   them show together */

/* What read gives on a display: whole events, as many as fit. */
#define INPUT_KEY   1           /* a key went down or up: code, state, modifiers, key */
#define INPUT_MOUSE 2           /* the pointer moved, a button changed, or the wheel
                                   turned: x, y, buttons, wheel */
#define INPUT_SCREEN 3          /* display_draw works now, or not any more: draw everything again */
struct input_event {
    int32_t type;
    uint32_t code;              /* which key: its USB HID usage number, whatever the layout */
    uint32_t state;             /* INPUT_RELEASED, _PRESSED or _REPEATED (held down) */
    uint32_t modifiers;         /* INPUT_SHIFT ...: held with it; its own bit, for one */
    int32_t key;                /* pressed: what it types, with the layout and modifiers: a
                                   character, a code above 127 (KEY_UP ... in
                                   keyboard.h), or 0 for nothing */
    int32_t x, y;               /* on the screen: 0,0 is the top left */
    uint32_t buttons;           /* held: 1 left, 2 right, 4 middle */
    int32_t wheel;              /* steps turned: positive is down, towards the hand */
};
#define INPUT_RELEASED 0
#define INPUT_PRESSED  1
#define INPUT_REPEATED 2
#define INPUT_SHIFT    1
#define INPUT_CTRL     2
#define INPUT_ALT      4
#define INPUT_WINDOWS  8
#define INPUT_CAPS     16       /* Caps Lock is on */

#define CHANNEL_NAME_MAX    32  /* with its first '/' and the '\0' */
#define CHANNEL_MESSAGE_MAX 4096 /* bytes in one message */

/* channel_peer: who had the other end when the channel was made. */
struct channel_peer {
    int32_t pid;
    uint32_t uid, gid;
    uint32_t denied;            /* DENY_ bits: what it had given up */
    uint32_t caps;              /* CAP_ bits: what it had           */
};

/* audio_open: a stream of samples to play (write) or to record (read), 16 bits
   each, signed; with 2 channels the left one comes first. The kernel mixes all
   programs' streams, and changes their rate to the card's. */
#define AUDIO_PLAY   1
#define AUDIO_RECORD 2
struct audio_format {
    uint32_t size;              /* sizeof(struct audio_format): it may grow (docs/abi.md) */
    uint32_t direction;         /* AUDIO_PLAY or AUDIO_RECORD                */
    uint32_t rate;              /* frames a second: 4000 to 192000           */
    uint32_t channels;          /* 1 or 2                                    */
};

/* audio_control(fd, command, value). The value is 0 where none is named. */
#define AUDIO_DRAIN  1          /* wait until all that was written was heard */
#define AUDIO_DROP   2          /* forget what is waiting to be played or read */
#define AUDIO_PAUSE  3          /* 1: play or record nothing for now; 0: go on */
#define AUDIO_VOLUME 4          /* 0 to 100: this stream's own, for playing  */
#define AUDIO_QUEUED 5          /* gives the frames written and not heard yet, or recorded and not read */
#define AUDIO_LOST   6          /* gives how often it ran dry; recording: the frames that nobody
                                   read in time                              */

/* deny: what a program gives up, for itself and for all that it starts, and
   never gets back. On files, it is then treated as a user who owns nothing:
   only what a file allows everyone is left (docs/apps.md). */
#define DENY_READ       1       /* reading what its user may read, but not everyone  */
#define DENY_WRITE      2       /* changing, making and deleting that                */
#define DENY_NETWORK    4       /* sockets                                           */
#define DENY_SOUND      8       /* playing sound, and changing /dev/volume           */
#define DENY_PROGRAMS  16       /* starting other programs (spawn and execve)        */
#define DENY_PROCESSES 32       /* signals to, and priorities of, programs that are
                                   neither itself nor its children                   */
#define DENY_MICROPHONE 64      /* recording (audio_open)                            */
#define DENY_ALL      127
#define DENY_AT_EXEC    1       /* deny's second argument: not now, but for the program
                                   that execve or spawn starts next                  */

/* Capabilities: what root may do and others may not, one by one
   (docs/security.md). Root has all of them, unless it limits itself. */
#define CAP_FILES        1      /* read and change every file and shared memory,
                                   whoever owns it, and give files away              */
#define CAP_READ_FILES   2      /* only read them, and search every directory        */
#define CAP_USERS        4      /* become any user or group                          */
#define CAP_PROCESSES    8      /* signals to, and priorities of, anyone's programs  */
#define CAP_RESOURCES   16      /* a priority above normal, CPU reservations, and
                                   higher hard and CPU limits                        */
#define CAP_MOUNT       32      /* mount and umount                                  */
#define CAP_NETWORK     64      /* the network card's address                        */
#define CAP_POWER      128      /* restart the machine and switch it off             */
#define CAP_DISPLAY    256      /* take the screen, keyboard and mouse; and manage the
                                   windows of another user's desktop                 */
#define CAP_SERVICES   512      /* what init does for others: services, restarting   */
#define CAP_MODULES   1024      /* put a (signed) module in the kernel, and take it out */
#define CAP_ALL       2047
/* Those that are about the machine as a whole: a program that gave up any
   right with deny has none of these. */
#define CAP_MANAGE (CAP_MOUNT | CAP_NETWORK | CAP_POWER | CAP_DISPLAY | CAP_SERVICES | CAP_MODULES)

/* capabilities(what, caps) */
#define CAPS_NOW         0      /* which do I have? `caps` is 0                      */
#define CAPS_LIMIT       1      /* never again have any but `caps`, nor may what I
                                   start; gives what is left                         */
#define CAPS_KEEP        2      /* still have `caps` when I am no longer root; I must
                                   have them now                                     */

/* The auxiliary vector: pairs of a number and a value on a new program's stack, after
   the environment's NULL. It is for the dynamic linker (docs/shared-libraries.md). */
#define AT_NULL    0            /* the end                                           */
#define AT_PHDR    3            /* where the program's own headers are, or 0         */
#define AT_PHENT   4            /* the size of one                                   */
#define AT_PHNUM   5            /* how many there are                                */
#define AT_PAGESZ  6
#define AT_BASE    7            /* where the dynamic linker is, or 0                 */
#define AT_ENTRY   9            /* where the program itself begins                   */
#define AT_SECURE 23            /* 1: it has other rights than who started it (set-user-id) */

/* ptrace(request, id, address, data, length): a debugger looks into another
   program, stops it and lets it go on (docs/debugger.md). `id` is the program's,
   or one of its threads'. While the program is watched, each event below stops
   all of its threads, and the debugger's waitpid gives its id and a status with
   WIFSTOPPED. All but TRACEME, ATTACH and INTERRUPT need it stopped, or give
   EBUSY. */
#define PTRACE_TRACEME    0     /* my parent watches me: I stop at my next execve,
                                   and end when it does                              */
#define PTRACE_CONT       7     /* go on, with the signal `data` (0: none)           */
#define PTRACE_SINGLESTEP 9     /* thread `id` runs one instruction, alone           */
#define PTRACE_GETREGS   12     /* thread `id`'s registers, to the struct at `data`  */
#define PTRACE_SETREGS   13     /* EBUSY inside a system call that has not ended     */
#define PTRACE_ATTACH    16     /* watch a running program: it stops                 */
#define PTRACE_DETACH    17     /* let go of it, without any breakpoint; goes on     */
#define PTRACE_READ      32     /* `length` bytes from `address` in it to `data`; gives
                                   how many: fewer if the rest is not there          */
#define PTRACE_WRITE     33     /* the other way; also where it may not write itself */
#define PTRACE_BREAK     34     /* a breakpoint at `address`                         */
#define PTRACE_UNBREAK   35     /* take it away                                      */
#define PTRACE_EVENT     36     /* why it stopped, to the struct at `data`           */
#define PTRACE_INTERRUPT 37     /* stop it now                                       */
#define PTRACE_THREADS   38     /* its threads' ids, to the `length` ints at `data`; gives
                                   how many there are                                */
#define PTRACE_MAP       39     /* the first region of its memory that ends after `address`,
                                   to the struct at `data`; ENOENT after the last    */
#define PTRACE_BREAKS_MAX 128   /* breakpoints in one program                        */

#define PTRACE_EVENT_SIGNAL 1   /* a signal came, or a fault: it has not arrived yet */
#define PTRACE_EVENT_BREAK  2   /* a breakpoint, before its instruction              */
#define PTRACE_EVENT_STEP   3   /* its single step is done                           */
#define PTRACE_EVENT_EXEC   4   /* it is a new program now, before its first instruction */
#define PTRACE_EVENT_STOP   5   /* ATTACH or INTERRUPT; or the thread that ran alone ended */
struct ptrace_event {
    uint32_t size;              /* sizeof(struct ptrace_event): it may grow (docs/abi.md) */
    int32_t kind;               /* PTRACE_EVENT_...                                  */
    int32_t thread;             /* the thread that it happened to                    */
    int32_t signal;             /* what waitpid's status says                        */
    uint64_t address;           /* the breakpoint; for a fault, the address it was about */
};

struct ptrace_map {
    uint32_t size;              /* sizeof(struct ptrace_map): it may grow (docs/abi.md) */
    int32_t prot;               /* PROT_READ, PROT_WRITE and PROT_EXEC               */
    uint64_t start, end;
    uint64_t offset;            /* the place in the file that `start` shows          */
    char name[128];             /* the program's whole path; the name of another file; or
                                   "[heap]", "[stack]", or "": memory of its own     */
};

struct ptrace_regs {
    uint32_t size;              /* sizeof(struct ptrace_regs): it may grow (docs/abi.md) */
    int32_t call;               /* the system call that it is inside of, or -1       */
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, rflags;
    uint64_t fs_base;           /* the thread's own data (TLS); not to be changed    */
};
