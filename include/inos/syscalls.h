/* inos system call numbers: the one list that the kernel's dispatch
   table (kernel/syscall/syscall.c) and the C library (user/lib) are both built from.

   How a program calls one (docs/syscalls.md has the whole ABI):
     rax       the number below
     rdi, rsi, rdx, r10, r8, r9   arguments 1 to 6
     syscall   (int 0x80 works too, more slowly)
     rax       the result: 0 or more on success, or -errno (-1 to -4095)
   rcx and r11 are overwritten; every other register is kept.

   The numbers are grouped by subject, with room to grow in each group.
   A number with no call behind it returns -ENOSYS. Numbers are never
   reused: a call that goes away leaves a gap. */
#pragma once

enum syscall_number {
    /* Files and directories (0-39) */
    SYS_READ        = 0,
    SYS_WRITE       = 1,
    SYS_OPEN        = 2,
    SYS_CLOSE       = 3,
    SYS_LSEEK       = 4,
    SYS_STAT        = 5,
    SYS_FSTAT       = 6,
    SYS_LSTAT       = 7,
    SYS_ACCESS      = 8,
    SYS_DUP         = 9,
    SYS_DUP2        = 10,
    SYS_PIPE        = 11,
    SYS_PIPE2       = 12,
    SYS_GETDENTS    = 13,
    SYS_MKDIR       = 14,
    SYS_RMDIR       = 15,
    SYS_UNLINK      = 16,
    SYS_RENAME      = 17,
    SYS_LINK        = 18,
    SYS_SYMLINK     = 19,
    SYS_READLINK    = 20,
    SYS_CHDIR       = 21,
    SYS_GETCWD      = 22,
    SYS_UMASK       = 23,
    SYS_CHMOD       = 24,
    SYS_FCHMOD      = 25,
    SYS_CHOWN       = 26,
    SYS_FCHOWN      = 27,
    SYS_SYNC        = 28,
    SYS_FCNTL       = 29,
    SYS_FTRUNCATE   = 30,
    SYS_POLL        = 31,
    SYS_IOCTL       = 32,   /* only the terminal's requests (inos/abi.h) */
    SYS_STATVFS     = 33,   /* how full the file system that holds a path is */
    SYS_MOUNT       = 34,   /* root only, as umount                          */
    SYS_UMOUNT      = 35,
    SYS_MOUNT_FLAGS = 36,   /* mount, saying whether it may be changed       */
    SYS_DISK_READ   = 37,   /* sectors of a disk, whatever is on it          */
    SYS_DISK_WRITE  = 38,
    SYS_DISK_CRYPT  = 39,   /* open and close an encrypted disk              */

    /* Processes (40-69) */
    SYS_EXIT        = 40,
    SYS_FORK        = 41,
    SYS_EXECVE      = 42,
    SYS_WAITPID     = 43,
    SYS_GETPID      = 44,
    SYS_GETPPID     = 45,
    SYS_KILL        = 46,
    SYS_SCHED_YIELD = 47,
    SYS_NANOSLEEP   = 48,
    SYS_GETPRIORITY = 49,
    SYS_SETPRIORITY = 50,
    SYS_GETRLIMIT   = 51,
    SYS_SETRLIMIT   = 52,
    SYS_SETSID      = 53,
    SYS_GETSID      = 54,
    SYS_SETPGID     = 55,
    SYS_GETPGID     = 56,
    SYS_SCHED_SETAFFINITY = 57,
    SYS_SCHED_GETAFFINITY = 58,
    SYS_GETCPU      = 59,

    /* Threads in programs: inos's own calls, which the C library's
       pthreads use (docs/syscalls.md). */
    SYS_THREAD_SPAWN = 60,
    SYS_THREAD_EXIT = 61,
    SYS_GETTID      = 62,
    SYS_SET_TLS     = 63,
    SYS_FUTEX       = 64,

    /* How the CPUs are shared (kernel/syscall/sys_sched.c). */
    SYS_SCHED_SETATTR = 65, /* a thread's class, nice value and reservation  */
    SYS_SCHED_GETATTR = 66,
    SYS_CPU_LIMIT   = 67,   /* a program's most, in percent of a CPU         */

    /* Memory (70-89) */
    SYS_MMAP        = 70,
    SYS_MUNMAP      = 71,
    SYS_MPROTECT    = 72,
    SYS_BRK         = 73,
    SYS_MLOCK       = 74,
    SYS_MUNLOCK     = 75,
    SYS_MSYNC       = 76,
    SYS_MADVISE     = 77,

    /* Signals (90-109) */
    SYS_SIGACTION   = 90,
    SYS_SIGPROCMASK = 91,
    SYS_SIGPENDING  = 92,
    SYS_SIGSUSPEND  = 93,
    SYS_SIGALTSTACK = 94,
    SYS_PAUSE       = 95,
    SYS_SIGRETURN   = 96,   /* the end of a handler: only the C library calls it */
    SYS_ALARM       = 97,

    /* Users and permissions (110-129) */
    SYS_GETUID      = 110,
    SYS_GETEUID     = 111,
    SYS_GETGID      = 112,
    SYS_GETEGID     = 113,
    SYS_SETUID      = 114,
    SYS_SETEUID     = 115,
    SYS_SETGID      = 116,
    SYS_SETEGID     = 117,
    SYS_CAPABILITIES = 118, /* what root may do, one by one (docs/security.md)  */

    /* Time and the system (130-149) */
    SYS_UNAME           = 130,
    SYS_GETTIMEOFDAY    = 131,
    SYS_CLOCK_GETTIME   = 132,
    SYS_CLOCK_GETRES    = 133,
    SYS_CLOCK_NANOSLEEP = 134,
    SYS_SYSINFO         = 135,
    SYS_GETRANDOM       = 136,
    SYS_REBOOT          = 137,
    SYS_LOG_WRITE       = 138,  /* say something in the system log               */
    SYS_LOG_READ        = 139,  /* read it                                       */

    /* Networking (150-179). Still the step-51 shapes: see docs/syscalls.md. */
    SYS_SOCKET      = 150,
    SYS_BIND        = 151,
    SYS_LISTEN      = 152,
    SYS_ACCEPT      = 153,
    SYS_CONNECT     = 154,
    SYS_SENDTO      = 155,
    SYS_RECVFROM    = 156,
    SYS_SOCKTIMEOUT = 157,
    SYS_PING        = 158,  /* one ICMP echo, and how long the answer took   */
    SYS_NET_RENEW   = 159,  /* ask DHCP for an address again (root only)     */

    SYS_SETSOCKOPT  = 160,
    SYS_GETSOCKOPT  = 161,
    SYS_SHUTDOWN    = 162,
    SYS_GETSOCKNAME = 163,
    SYS_GETPEERNAME = 164,
    SYS_PING_ADDRESS = 165, /* ping, for IPv6 too: takes a net_address       */
    SYS_NET_CONFIGURE = 166,/* a fixed IPv4 address, or DHCP (root only)     */

    /* IPC (180-199) */
    SYS_SHM_OPEN    = 180,
    SYS_SHM_UNLINK  = 181,
    SYS_CHANNEL_LISTEN  = 182,  /* channels: messages between programs on this */
    SYS_CHANNEL_CONNECT = 183,  /* machine, which can carry an open file       */
    SYS_CHANNEL_ACCEPT  = 184,
    SYS_CHANNEL_SEND    = 185,
    SYS_CHANNEL_RECEIVE = 186,
    SYS_CHANNEL_PEER    = 187,
    SYS_OPENPTY         = 188,  /* a pseudo-terminal: its master and slave ends */
    SYS_EVENTFD         = 189,  /* a counter that poll can wait for            */
    SYS_SOCKETPAIR      = 190,  /* two Unix sockets, connected                 */
    SYS_UNIX_SOCKET     = 191,  /* Unix sockets: a two-way channel between     */
    SYS_UNIX_BIND       = 192,  /* programs on this machine                    */
    SYS_UNIX_LISTEN     = 193,
    SYS_UNIX_ACCEPT     = 194,
    SYS_UNIX_CONNECT    = 195,
    SYS_UNIX_SEND       = 196,  /* can pass an open file, as channel_send      */
    SYS_UNIX_RECEIVE    = 197,
    SYS_UNIX_SHUTDOWN   = 198,
    SYS_UNIX_PEER       = 199,

    /* inos's own calls (200-249): no POSIX equivalent */
    SYS_SPAWN       = 200,  /* start a program as a child, with its standard files */
    /* 201-203, 206 and 207 were windows, when the desktop was in the kernel. */
    SYS_VMSTAT      = 204,  /* this program's paging counters                  */
    SYS_SYSCALL_STATS = 205,/* how often each call has been made               */
    SYS_DISPLAY_OPEN = 208, /* take the screen, keyboard and mouse (a display server) */
    SYS_DISPLAY_PRESENT = 209, /* show part of its picture                     */
    SYS_DISPLAY_CURSOR = 210,  /* move or hide the pointer                     */
    SYS_DISPLAY_INFO = 211,    /* its size, for who got the descriptor from another program */
    SYS_DENY        = 212,  /* give up rights for good (docs/apps.md)          */
    SYS_MODULE_LOAD = 213,  /* add a signed module to the kernel (docs/modules.md) */
    SYS_MODULE_UNLOAD = 214,
    SYS_DEVICE_WATCH = 215, /* a descriptor that says when a device comes or goes */
    SYS_AUDIO_OPEN  = 216,  /* a stream of sound, to play or to record         */
    SYS_AUDIO_CONTROL = 217,/* pause it, its volume, wait for its end          */
    SYS_CHANNEL_APP = 218,  /* which app connected to this server              */
    SYS_PTRACE      = 219,  /* watch and control another program (a debugger)  */
    SYS_DISPLAY_SHOW = 220,    /* show several parts of its picture at once    */
    SYS_DISPLAY_DRAW = 221,    /* have the graphics card draw                  */
    SYS_BUGGY_PEEK  = 240,  /* demo builds only (make DEMO_BUGS=1): reads a pointer (step 39) */
    SYS_BUGGY_CALL  = 241,  /* demo builds only (make DEMO_BUGS=1): calls a pointer (step 39) */

    SYS_COUNT       = 256   /* the size of the table */
};
