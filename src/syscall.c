#include "syscall_internal.h"
#include "cpu.h"
#include "cpu_features.h"
#include "gdt.h"
#include "heap.h"
#include "lock.h"
#include "print.h"
#include "signal.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "trace.h"
#include "tsc.h"

/* The system call layer. A program puts a call number in rax and its
   arguments in rdi, rsi, rdx, r10, r8 and r9, and runs syscall (or int
   0x80). syscall_dispatch looks the number up in `table`, below, and calls
   that function with the frame. Every call returns its result, 0 or more,
   or a negative error number (-ENOENT ...): the C library turns that into
   -1 and errno. docs/syscalls.md describes every call. */

/* Two deliberately buggy system calls, for the exploit demo (step 39).
   Real kernels get bugs like these by accident: a pointer the kernel
   trusts, that a program has made point into its own memory. They are
   only built with `make DEMO_BUGS=1` (item 74): otherwise the numbers
   have no call behind them, and return -ENOSYS like any unused number. */
#ifdef INOS_DEMO_BUGS
static int64_t sys_buggy_peek(struct interrupt_frame *f) {
    return *(volatile int64_t *)ARG1;           /* bug: no copy_from_user */
}

static int64_t sys_buggy_call(struct interrupt_frame *f) {
    int64_t (*function)(void) = (int64_t (*)(void))ARG1;
    return function();                          /* bug: runs whatever it is given */
}
#endif

/* ---- The table ----------------------------------------------------------------- */

static int64_t sys_syscall_stats(struct interrupt_frame *f);

struct syscall_entry {
    syscall_fn fn;
    const char *name;
    enum call_restart restart;      /* after a signal, once it returned -EINTR */
};

#define CALL(nr, fn, name) [nr] = { fn, name, RESTART_NEVER }
/* A call that only returns -EINTR when it has done nothing yet, and so can
   be made again (SA_RESTART). One with a time limit returns -EINTR_TIMED. */
#define CALL_AGAIN(nr, fn, name) [nr] = { fn, name, RESTART_CALL }
/* One that waits for a signal, or that POSIX says a handler always ends. */
#define CALL_WAITS(nr, fn, name) [nr] = { fn, name, RESTART_NO_HANDLER }

static const struct syscall_entry table[SYS_COUNT] = {
    /* Files and directories */
    CALL_AGAIN(SYS_READ, sys_read, "read"),
    CALL_AGAIN(SYS_WRITE, sys_write, "write"),
    CALL(SYS_OPEN, sys_open, "open"),
    CALL(SYS_CLOSE, sys_close, "close"),
    CALL(SYS_LSEEK, sys_lseek, "lseek"),
    CALL(SYS_STAT, sys_stat, "stat"),
    CALL(SYS_FSTAT, sys_fstat, "fstat"),
    CALL(SYS_SHM_OPEN, sys_shm_open, "shm_open"),
    CALL(SYS_SHM_UNLINK, sys_shm_unlink, "shm_unlink"),
    CALL(SYS_LSTAT, sys_lstat, "lstat"),
    CALL(SYS_ACCESS, sys_access, "access"),
    CALL(SYS_DUP, sys_dup, "dup"),
    CALL(SYS_DUP2, sys_dup2, "dup2"),
    CALL(SYS_PIPE, sys_pipe, "pipe"),
    CALL(SYS_PIPE2, sys_pipe2, "pipe2"),
    CALL(SYS_GETDENTS, sys_getdents, "getdents"),
    CALL(SYS_MKDIR, sys_mkdir, "mkdir"),
    CALL(SYS_RMDIR, sys_rmdir, "rmdir"),
    CALL(SYS_UNLINK, sys_unlink, "unlink"),
    CALL(SYS_RENAME, sys_rename, "rename"),
    CALL(SYS_LINK, sys_link, "link"),
    CALL(SYS_SYMLINK, sys_symlink, "symlink"),
    CALL(SYS_READLINK, sys_readlink, "readlink"),
    CALL(SYS_CHDIR, sys_chdir, "chdir"),
    CALL(SYS_GETCWD, sys_getcwd, "getcwd"),
    CALL(SYS_UMASK, sys_umask, "umask"),
    CALL_AGAIN(SYS_IOCTL, sys_ioctl, "ioctl"),
    CALL(SYS_CHMOD, sys_chmod, "chmod"),
    CALL(SYS_FCHMOD, sys_fchmod, "fchmod"),
    CALL(SYS_CHOWN, sys_chown, "chown"),
    CALL(SYS_FCHOWN, sys_fchown, "fchown"),
    CALL(SYS_SYNC, sys_sync, "sync"),
    CALL(SYS_FCNTL, sys_fcntl, "fcntl"),
    CALL(SYS_FTRUNCATE, sys_ftruncate, "ftruncate"),
    CALL_WAITS(SYS_POLL, sys_poll, "poll"),
    CALL(SYS_STATVFS, sys_statvfs, "statvfs"),
    CALL(SYS_MOUNT, sys_mount, "mount"),
    CALL(SYS_MOUNT_FLAGS, sys_mount_flags, "mount_flags"),
    CALL(SYS_DISK_READ, sys_disk_read, "disk_read"),
    CALL(SYS_DISK_WRITE, sys_disk_write, "disk_write"),
    CALL(SYS_DISK_CRYPT, sys_disk_crypt, "disk_crypt"),
    CALL(SYS_UMOUNT, sys_umount, "umount"),
    /* Processes */
    CALL(SYS_EXIT, sys_exit, "exit"),
    CALL(SYS_FORK, sys_fork, "fork"),
    CALL(SYS_EXECVE, sys_execve, "execve"),
    CALL_AGAIN(SYS_PTRACE, sys_ptrace, "ptrace"),
    CALL_AGAIN(SYS_WAITPID, sys_waitpid, "waitpid"),
    CALL(SYS_GETPID, sys_getpid, "getpid"),
    CALL(SYS_THREAD_SPAWN, sys_thread_spawn, "thread_spawn"),
    CALL(SYS_THREAD_EXIT, sys_thread_exit, "thread_exit"),
    CALL(SYS_GETTID, sys_gettid, "gettid"),
    CALL(SYS_SET_TLS, sys_set_tls, "set_tls"),
    CALL_AGAIN(SYS_FUTEX, sys_futex, "futex"),
    CALL(SYS_GETPPID, sys_getppid, "getppid"),
    CALL(SYS_KILL, sys_kill, "kill"),
    CALL(SYS_SCHED_YIELD, sys_sched_yield, "sched_yield"),
    CALL_WAITS(SYS_NANOSLEEP, sys_nanosleep, "nanosleep"),
    CALL(SYS_GETPRIORITY, sys_getpriority, "getpriority"),
    CALL(SYS_SETPRIORITY, sys_setpriority, "setpriority"),
    CALL(SYS_GETRLIMIT, sys_getrlimit, "getrlimit"),
    CALL(SYS_SETRLIMIT, sys_setrlimit, "setrlimit"),
    CALL(SYS_SETSID, sys_setsid, "setsid"),
    CALL(SYS_GETSID, sys_getsid, "getsid"),
    CALL(SYS_SETPGID, sys_setpgid, "setpgid"),
    CALL(SYS_GETPGID, sys_getpgid, "getpgid"),
    CALL(SYS_SCHED_SETAFFINITY, sys_sched_setaffinity, "sched_setaffinity"),
    CALL(SYS_SCHED_GETAFFINITY, sys_sched_getaffinity, "sched_getaffinity"),
    CALL(SYS_GETCPU, sys_getcpu, "getcpu"),
    CALL(SYS_SCHED_SETATTR, sys_sched_setattr, "sched_setattr"),
    CALL(SYS_SCHED_GETATTR, sys_sched_getattr, "sched_getattr"),
    CALL(SYS_CPU_LIMIT, sys_cpu_limit, "cpu_limit"),
    /* Memory */
    CALL(SYS_MMAP, sys_mmap, "mmap"),
    CALL(SYS_MUNMAP, sys_munmap, "munmap"),
    CALL(SYS_MPROTECT, sys_mprotect, "mprotect"),
    CALL(SYS_BRK, sys_brk, "brk"),
    CALL(SYS_MLOCK, sys_mlock, "mlock"),
    CALL(SYS_MUNLOCK, sys_munlock, "munlock"),
    CALL(SYS_MSYNC, sys_msync, "msync"),
    CALL(SYS_MADVISE, sys_madvise, "madvise"),
    /* Signals (sigreturn is handled before the table: it rewrites the frame) */
    CALL(SYS_SIGACTION, sys_sigaction, "sigaction"),
    CALL(SYS_SIGPROCMASK, sys_sigprocmask, "sigprocmask"),
    CALL(SYS_SIGPENDING, sys_sigpending, "sigpending"),
    CALL_WAITS(SYS_SIGSUSPEND, sys_sigsuspend, "sigsuspend"),
    CALL(SYS_SIGALTSTACK, sys_sigaltstack, "sigaltstack"),
    CALL_WAITS(SYS_PAUSE, sys_pause, "pause"),
    CALL(SYS_ALARM, sys_alarm, "alarm"),
    /* Users */
    CALL(SYS_GETUID, sys_getuid, "getuid"),
    CALL(SYS_GETEUID, sys_geteuid, "geteuid"),
    CALL(SYS_GETGID, sys_getgid, "getgid"),
    CALL(SYS_GETEGID, sys_getegid, "getegid"),
    CALL(SYS_SETUID, sys_setuid, "setuid"),
    CALL(SYS_SETEUID, sys_seteuid, "seteuid"),
    CALL(SYS_SETGID, sys_setgid, "setgid"),
    CALL(SYS_SETEGID, sys_setegid, "setegid"),
    CALL(SYS_CAPABILITIES, sys_capabilities, "capabilities"),
    /* Time and the system */
    CALL(SYS_UNAME, sys_uname, "uname"),
    CALL(SYS_GETTIMEOFDAY, sys_gettimeofday, "gettimeofday"),
    CALL(SYS_CLOCK_GETTIME, sys_clock_gettime, "clock_gettime"),
    CALL(SYS_CLOCK_GETRES, sys_clock_getres, "clock_getres"),
    CALL_WAITS(SYS_CLOCK_NANOSLEEP, sys_clock_nanosleep, "clock_nanosleep"),
    CALL(SYS_SYSINFO, sys_sysinfo, "sysinfo"),
    CALL(SYS_GETRANDOM, sys_getrandom, "getrandom"),
    CALL(SYS_REBOOT, sys_reboot, "reboot"),
    CALL(SYS_LOG_WRITE, sys_log_write, "log_write"),
    CALL(SYS_LOG_READ, sys_log_read, "log_read"),
    /* Networking */
    CALL(SYS_SOCKET, sys_socket, "socket"),
    CALL(SYS_BIND, sys_bind, "bind"),
    CALL(SYS_LISTEN, sys_listen, "listen"),
    CALL_AGAIN(SYS_ACCEPT, sys_accept, "accept"),
    CALL(SYS_CONNECT, sys_connect, "connect"),
    CALL_AGAIN(SYS_SENDTO, sys_sendto, "sendto"),
    CALL_AGAIN(SYS_RECVFROM, sys_recvfrom, "recvfrom"),
    CALL(SYS_SOCKTIMEOUT, sys_socktimeout, "socktimeout"),
    CALL(SYS_PING, sys_ping, "ping"),
    CALL(SYS_NET_RENEW, sys_net_renew, "net_renew"),
    CALL(SYS_SETSOCKOPT, sys_setsockopt, "setsockopt"),
    CALL(SYS_GETSOCKOPT, sys_getsockopt, "getsockopt"),
    CALL(SYS_SHUTDOWN, sys_shutdown, "shutdown"),
    CALL(SYS_GETSOCKNAME, sys_getsockname, "getsockname"),
    CALL(SYS_GETPEERNAME, sys_getpeername, "getpeername"),
    CALL(SYS_PING_ADDRESS, sys_ping_address, "ping_address"),
    CALL(SYS_NET_CONFIGURE, sys_net_configure, "net_configure"),
    /* inos's own */
    CALL(SYS_SPAWN, sys_spawn, "spawn"),
    CALL(SYS_DENY, sys_deny, "deny"),
    CALL(SYS_MODULE_LOAD, sys_module_load, "module_load"),
    CALL(SYS_MODULE_UNLOAD, sys_module_unload, "module_unload"),
    CALL(SYS_DISPLAY_OPEN, sys_display_open, "display_open"),
    CALL(SYS_DISPLAY_INFO, sys_display_info, "display_info"),
    CALL(SYS_DISPLAY_PRESENT, sys_display_present, "display_present"),
    CALL(SYS_DISPLAY_CURSOR, sys_display_cursor, "display_cursor"),
    CALL(SYS_DISPLAY_SHOW, sys_display_show, "display_show"),
    CALL(SYS_DISPLAY_DRAW, sys_display_draw, "display_draw"),
    CALL(SYS_CHANNEL_LISTEN, sys_channel_listen, "channel_listen"),
    CALL(SYS_CHANNEL_CONNECT, sys_channel_connect, "channel_connect"),
    CALL_AGAIN(SYS_CHANNEL_ACCEPT, sys_channel_accept, "channel_accept"),
    CALL_AGAIN(SYS_CHANNEL_SEND, sys_channel_send, "channel_send"),
    CALL_AGAIN(SYS_CHANNEL_RECEIVE, sys_channel_receive, "channel_receive"),
    CALL(SYS_CHANNEL_PEER, sys_channel_peer, "channel_peer"),
    CALL(SYS_OPENPTY, sys_openpty, "openpty"),
    CALL(SYS_EVENTFD, sys_eventfd, "eventfd"),
    CALL(SYS_SOCKETPAIR, sys_socketpair, "socketpair"),
    CALL(SYS_UNIX_SOCKET, sys_unix_socket, "unix_socket"),
    CALL(SYS_UNIX_BIND, sys_unix_bind, "unix_bind"),
    CALL(SYS_UNIX_LISTEN, sys_unix_listen, "unix_listen"),
    CALL_AGAIN(SYS_UNIX_ACCEPT, sys_unix_accept, "unix_accept"),
    CALL_AGAIN(SYS_UNIX_CONNECT, sys_unix_connect, "unix_connect"),
    CALL_AGAIN(SYS_UNIX_SEND, sys_unix_send, "unix_send"),
    CALL_AGAIN(SYS_UNIX_RECEIVE, sys_unix_receive, "unix_receive"),
    CALL(SYS_UNIX_SHUTDOWN, sys_unix_shutdown, "unix_shutdown"),
    CALL(SYS_UNIX_PEER, sys_unix_peer, "unix_peer"),
    CALL(SYS_DEVICE_WATCH, sys_device_watch, "device_watch"),
    CALL(SYS_AUDIO_OPEN, sys_audio_open, "audio_open"),
    CALL_AGAIN(SYS_AUDIO_CONTROL, sys_audio_control, "audio_control"),
    CALL(SYS_CHANNEL_APP, sys_channel_app, "channel_app"),
    CALL(SYS_VMSTAT, sys_vmstat, "vmstat"),
    CALL(SYS_SYSCALL_STATS, sys_syscall_stats, "syscall_stats"),
#ifdef INOS_DEMO_BUGS
    CALL(SYS_BUGGY_PEEK, sys_buggy_peek, "buggy_peek"),
    CALL(SYS_BUGGY_CALL, sys_buggy_call, "buggy_call"),
#endif
};

/* How often each call ran, failed, and how long it took: per CPU, so
   that counting needs no lock and no shared cache line. Each CPU only
   writes its own row, with interrupts off. */
static struct syscall_stat stats[MAX_CPUS][SYS_COUNT];

void syscall_get_stats(struct syscall_stat *out) {
    memset(out, 0, sizeof(struct syscall_stat) * SYS_COUNT);
    for (int c = 0; c < cpu_count; c++) {
        for (int n = 0; n < SYS_COUNT; n++) {
            out[n].calls += stats[c][n].calls;
            out[n].errors += stats[c][n].errors;
            out[n].tsc += stats[c][n].tsc;
        }
    }
}

const char *syscall_name(int number) {
    return number >= 0 && number < SYS_COUNT ? table[number].name : NULL;
}

void syscall_reset_stats(void) {
    memset(stats, 0, sizeof(stats));
}

static int64_t sys_syscall_stats(struct interrupt_frame *f) {
    uint64_t count = ARG2 < SYS_COUNT ? ARG2 : SYS_COUNT;
    struct syscall_stat *all = kmalloc(sizeof(*all) * SYS_COUNT);   /* too big for the kernel stack */
    if (all == NULL) return -ENOMEM;
    syscall_get_stats(all);
    bool ok = copy_to_user(ARG1, all, count * sizeof(*all));
    kfree(all);
    return ok ? (int64_t)count : -EFAULT;
}

/* Interrupts on while a system call runs (see syscall_dispatch). */
static bool irqs_in_syscalls = true;

void syscall_set_irqs(bool on) {
    irqs_in_syscalls = on;
}

bool syscall_irqs(void) {
    return irqs_in_syscalls;
}

/* Both ways in (int 0x80's interrupt gate, and the syscall instruction
   with IF in SFMASK) arrive here with interrupts off, the registers
   saved in `frame`. The call itself runs with interrupts ON: a long one
   (exec, a big read from the cache, fork) no longer holds off the timer,
   IPIs and devices on this CPU, and can be preempted like user code.
   That is safe because per-CPU data in the kernel is only touched with
   interrupts off (the PMM's and slabs' caches, thread_current), locks
   switch them off themselves, and a kill waits for the call's end
   (in_syscall). The parts here that use per-CPU state, the counters and
   the way back (syscall_iretq), run with interrupts off again. */
void syscall_dispatch(struct interrupt_frame *frame) {
    uint64_t number = frame->rax;
    struct thread *me = thread_current();
    me->user_frame = frame;
    bool stepped = me->trace_step;  /* by a debugger, over this call */
    if (number == SYS_SIGRETURN) {
        signal_return(frame);       /* every register as before the handler */
        signal_deliver(frame);      /* and the next signal, if one waits */
        trace_leave(frame, stepped);
        /* After signal_deliver, which may have stopped us and let us go
           on another CPU: RCX and R11 came back too, so not sysret. */
        cpu_current()->syscall_iretq = 1;
        return;
    }
    int64_t result = -ENOSYS;
    enum call_restart restart = RESTART_NEVER;
    uint64_t start = tsc_now();
    if (number < SYS_COUNT) stats[cpu_current()->index][number].calls++;
    if (number < SYS_COUNT && table[number].fn) {
        __atomic_add_fetch(&me->in_syscall, 1, __ATOMIC_SEQ_CST);
        if (irqs_in_syscalls) __asm__ volatile ("sti" ::: "memory");
        if (__atomic_load_n(&me->reclaim_busy, __ATOMIC_SEQ_CST)) thread_reclaim_wait(me);   /* swap is taking pages */
        result = table[number].fn(frame);
        syscall_put_borrowed(me);   /* the files it used (get_file) */
        if (me->mutexes_held != 0) {    /* others will wait for it for ever: say who did it */
            kprintf_error("[kernel] system call %lu (%s) returned with a mutex held\n",
                          number, table[number].name);
            idt_count_kernel_fault();
        }
        __asm__ volatile ("cli" ::: "memory");
        __atomic_sub_fetch(&me->in_syscall, 1, __ATOMIC_SEQ_CST);
        if (result == -EINTR) restart = table[number].restart;
        else if (result == -EINTR_TIMED) result = -EINTR;
    }
    me->sys_tsc += tsc_now() - start;   /* kernel time, for the time command */
    if (number < SYS_COUNT) {       /* perhaps on another CPU now: count it there */
        struct syscall_stat *s = &stats[cpu_current()->index][number];
        s->tsc += tsc_now() - start;
        if (result < 0 && result >= -ERRNO_MAX) s->errors++;
    }
    frame->rax = (uint64_t)result;  /* the stub's pops put this in the user's rax */
    /* Killed while it slept in here (a pipe, a wait)? End it now, on the
       way out, holding nothing. */
    int killed_by = thread_killed_by(me);
    if (killed_by && me->mutexes_held == 0) exit_program_signal(killed_by);
    thread_check_limits();          /* its CPU time: it may have to wait, or get a signal */
    signal_deliver_interrupted(frame, number, restart);     /* a handler to run first? */
    if (me->saved_mask_valid) {     /* sigsuspend, but no handler ran: the mask goes back */
        me->signal_mask = me->saved_mask;
        me->saved_mask_valid = false;
    }
    trace_leave(frame, stepped);
}

/* ---- The syscall instruction ------------------------------------------- */

#define MSR_EFER   0xC0000080
#define MSR_STAR   0xC0000081           /* the selectors syscall and sysret load */
#define MSR_LSTAR  0xC0000082           /* where syscall jumps                   */
#define MSR_SFMASK 0xC0000084           /* RFLAGS bits syscall clears            */
#define EFER_SCE   (1u << 0)            /* System Call Extensions: allow syscall */

#define RFLAGS_TF  (1u << 8)
#define RFLAGS_IF  (1u << 9)
#define RFLAGS_DF  (1u << 10)
#define RFLAGS_NT  (1u << 14)
#define RFLAGS_AC  (1u << 18)

void syscall_entry(void);               /* syscall_entry.asm */

static uint64_t msr_read(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static void msr_write(uint32_t msr, uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

void syscall_init_cpu(void) {
    /* STAR bits 32-47: syscall loads CS from it and SS from it + 8 (0x08
       and 0x10). Bits 48-63: sysret loads SS from it + 8 and CS from it
       + 16: 0x18 and 0x20, our user data and code. That is why the GDT
       has user data before user code. The 3 is the privilege level: Intel
       CPUs (and QEMU's emulated one) put it in both selectors themselves,
       AMD CPUs only in CS. Without it a program would run with SS 0x18,
       and the iretq after its next interrupt would fault. */
    msr_write(MSR_STAR, ((uint64_t)((USER_DATA - 8) | 3) << 48) | ((uint64_t)KERNEL_CODE << 32));
    msr_write(MSR_LSTAR, (uint64_t)syscall_entry);
    /* Interrupts off, like int 0x80's interrupt gate; no single-stepping
       into the kernel; the direction flag clear for C; and AC clear, so
       SMAP is on from the first instruction. */
    msr_write(MSR_SFMASK, RFLAGS_IF | RFLAGS_TF | RFLAGS_DF | RFLAGS_NT | RFLAGS_AC);
    msr_write(MSR_EFER, msr_read(MSR_EFER) | EFER_SCE);
    cpu_on.syscall = true;                  /* every x86-64 CPU has it */
}
