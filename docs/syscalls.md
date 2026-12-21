# The inos system call ABI

inos does not copy Linux's syscall ABI. It has its own, which this page
describes, and aims for POSIX behaviour where that is practical.

Programs never use call numbers themselves. They call the C library in
`user/lib`, which has the POSIX headers (`unistd.h`, `fcntl.h`,
`sys/wait.h`, `sys/mman.h`, `signal.h`, `time.h` and others). `libc.h`
brings in all of them. The kernel and the library are both built from the
same three headers, so they cannot disagree:

| Header | What it holds |
| --- | --- |
| [`include/inos/syscalls.h`](../include/inos/syscalls.h) | The call numbers (`enum syscall_number`) |
| [`include/inos/errno.h`](../include/inos/errno.h) | The error numbers |
| [`include/inos/abi.h`](../include/inos/abi.h) | Flags (`O_`, `PROT_`, `MAP_`, `SIG`, `SA_` ...) and structures (`struct stat`, `struct timespec` ...) |

## Calling convention

| Register | Use |
| --- | --- |
| `rax` | The call number on the way in, the result on the way out |
| `rdi`, `rsi`, `rdx`, `r10`, `r8`, `r9` | Arguments 1 to 6 |
| `rcx`, `r11` | Overwritten by the `syscall` instruction |

Enter with `syscall`. `int 0x80` also works, but it is slower. Every other
register is kept.

**Results.** A result from 0 upward means success. A result from -1 to -4095
is `-errno`: the call failed. The library's wrappers turn that into a
return value of -1 with `errno` set, as POSIX functions do. `mmap` gives
`MAP_FAILED` instead. `clock_nanosleep` returns the error number itself.

**Inside the kernel.** `syscall_dispatch` (`src/syscall.c`) looks the number
up in `table`, an array of `{ function, name }` indexed by the number. Every
call has the same shape, `int64_t sys_x(struct interrupt_frame *f)`, and
reads its arguments as `ARG1` to `ARG6`. A number with no entry returns
`-ENOSYS`. Numbers are grouped by subject, with room in each group, and are
never reused. The dispatcher also counts calls, errors and time per call,
per CPU. `syscall_stats()` reads those counts, and the shell's `syscalls`
command shows them.

## Program start

The kernel starts a program at its ELF entry point. The stack is laid out
as the System V ABI says:

```
rsp -> argc
       argv[0] ... argv[argc-1], NULL
       envp[0] ... NULL
       the strings
```

All of this must fit in one page (`ARG_MAX`, 4096 bytes), or `execve` fails
with `E2BIG`. `_start` (`user/start.c`) passes it to `__libc_start`, which
sets `environ` and calls `main(argc, argv, envp)`. When `main` returns, its
result goes to `exit`.

The shell and `spawn` build `argv` by splitting the argument line at
spaces. `argv[0]` is the program's name.

## The calls

Status: **yes** means implemented, **partial** means implemented with the limit
given, **no** means not implemented yet. A call marked **no** has no table
entry, so it returns `ENOSYS`.

### Files and directories

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 0 | `read(fd, buf, n)` | yes | At most 64 KiB per call. Pipes and the terminal give short reads |
| 1 | `write(fd, buf, n)` | yes | `O_APPEND` writes at the end. A pipe with no reader gives `SIGPIPE`, then `EPIPE` |
| 2 | `open(path, flags, mode)` | partial | `O_RDONLY`, `O_WRONLY`, `O_RDWR`, `O_CREAT`, `O_EXCL`, `O_TRUNC`, `O_APPEND`, `O_DIRECTORY`, `O_CLOEXEC` and `O_NONBLOCK` (pipes) work. `mode` and the umask are not stored yet: each file system gives new files its own default permissions |
| 3 | `close(fd)` | yes | |
| 4 | `lseek(fd, off, whence)` | yes | Pipes, sockets and the terminal give `ESPIPE`. On a directory, only `SEEK_SET` works (for `rewinddir`) |
| 5, 7 | `stat`, `lstat` | yes | `lstat` does not follow a final symbolic link |
| 6 | `fstat(fd, st)` | yes | Pipes report `S_IFIFO`, the terminal and windows `S_IFCHR`, sockets `S_IFSOCK` |
| 8 | `access(path, mode)` | yes | Everyone is root, so only whether the file exists can fail |
| 9, 10 | `dup`, `dup2` | yes | The new descriptor shares the offset and flags, and has `FD_CLOEXEC` clear |
| 11, 12 | `pipe`, `pipe2(fds, flags)` | yes | Each pipe holds 4 KiB. `pipe2` takes `O_CLOEXEC` and `O_NONBLOCK` |
| 13 | `getdents(fd, buf, n)` | yes | Fills `buf` with `struct inos_dirent` records. `opendir` and `readdir` are built on it |
| 14, 15 | `mkdir`, `rmdir` | yes | `rmdir` of a directory that is not empty gives `ENOTEMPTY` |
| 16 | `unlink(path)` | yes | A directory gives `EISDIR`: use `rmdir` |
| 17 | `rename(from, to)` | yes | Replaces an existing `to` of the same kind. Across file systems gives `EXDEV` |
| 18, 19, 20 | `link`, `symlink`, `readlink` | yes | On ext2. FAT32 has no links |
| 21, 22 | `chdir`, `getcwd` | yes | |
| 23 | `umask(mask)` | partial | The mask is kept and inherited, but not applied yet (see `open`) |
| 24-27 | `chmod`, `fchmod`, `chown`, `fchown` | no | The VFS cannot change permissions or owners yet |
| 28 | `sync()` | yes | The block cache writes through, so there is nothing to wait for |
| 29 | `fcntl(fd, cmd, arg)` | yes | `F_DUPFD`, `F_GETFD`, `F_SETFD`, `F_GETFL`, `F_SETFL` (`O_APPEND`, `O_NONBLOCK`) |
| 30 | `ftruncate(fd, len)` | partial | Only to 0, or to the current size |

A process can have 32 descriptors open (`RLIMIT_NOFILE`).

### Processes

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 40 | `exit(code)` | yes | |
| 41 | `fork()` | yes | Copy-on-write: see below |
| 42 | `execve(path, argv, envp)` | yes | `path` is used exactly as given. The library's `execvp` and `execlp` look in `/bin`. Caught signals go back to `SIG_DFL`, and `FD_CLOEXEC` descriptors close |
| 43 | `waitpid(pid, status, options)` | yes | `pid` > 0, -1, 0 or < -1 (a process group). Options: `WNOHANG`, `WUNTRACED`, `WCONTINUED`. Status is in POSIX form (`WIFEXITED` ...) |
| 44, 45 | `getpid`, `getppid` | yes | `getppid` is 0 for a program the kernel's shell started. An orphan keeps its parent's old id |
| 46 | `kill(pid, sig)` | yes | `pid` 0 or < -1 sends to a process group. Signal 0 only checks that the process exists |
| 47 | `sched_yield()` | yes | |
| 48 | `nanosleep(req, rem)` | partial | Sleeps in 10 ms ticks, and at least as long as asked. Signals do not cut it short yet; they arrive when it ends |
| 49, 50 | `getpriority`, `setpriority` | partial | `PRIO_PROCESS` only. Nice values run from -10 to 10 (others are clamped) |
| 51, 52 | `getrlimit`, `setrlimit` | partial | Kept for all limits. Enforced: `RLIMIT_NOFILE`, and `RLIMIT_DATA` (the heap) |
| 53, 54 | `setsid`, `getsid` | yes | |
| 55, 56 | `setpgid`, `getpgid` | yes | The process group is also what Ctrl+C signals |
| 200 | `spawn(request)` | yes | inos's own: start a program as a child, choosing its standard files. Wait for it with `waitpid` |

**Exit codes.** A process that ended by signal S has wait status S
(`WIFSIGNALED`). The shell shows its exit code as 128 + S: 139 for a crash,
130 for Ctrl+C.

**fork and copy-on-write.** `fork` copies the page tables, not the pages.
Each private writable page becomes read-only in both processes and is
marked `PTE_COW` (bit 9). The first write to it faults, and `vm_fault`
gives the writer its own copy. If nobody else still maps the page, it is
made writable again with no copy. The PMM keeps a 16-bit share count per
frame (`pmm_page_share`, `pmm_page_put`). `MAP_SHARED` pages are marked
`PTE_SHARED` (bit 10) and stay shared and writable. The child gets copies
of the descriptors (sharing open files), signal handlers and mask, working
directory, environment, ids and limits. No signals are pending in the
child, and no alarm is set.

### Memory

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 70 | `mmap(addr, len, prot, flags, fd, off)` | partial | `MAP_PRIVATE` or `MAP_SHARED`, plus `MAP_ANONYMOUS`, `MAP_FIXED` and `MAP_POPULATE`. `addr` without `MAP_FIXED` is a hint. `MAP_SHARED` with `PROT_WRITE` works for anonymous memory only, because nothing writes pages back to files yet (`ENOTSUP`) |
| 71 | `munmap(addr, len)` | yes | Can split a region. Unmapping nothing is not an error |
| 72 | `mprotect(addr, len, prot)` | yes | For `mmap` regions and the program's own segments. `PROT_NONE` pages stay mapped but out of reach. Gives `ENOMEM` if part of the range is not mapped |
| 73 | `brk(end)` | yes | Returns the new end, or the old one if it cannot move (as Linux does). `brk` and `sbrk` in the library. The heap starts at 0x10000000 and grows to 256 MiB |
| 74, 75 | `mlock`, `munlock` | yes | Nothing is ever paged out, so `mlock` maps the range now |
| 76 | `msync` | yes | Nothing to write back |
| 77 | `madvise` | yes | `MADV_DONTNEED` drops the private pages, which read back as zero (or from the file). `MADV_WILLNEED` maps the pages now. Other advice is accepted |
| 204 | `vmstat(stats)` | yes | inos's own: page faults, image pages, and copy-on-write copies |

Pages are mapped on first touch (demand paging), so a 64 MiB `mmap` costs
nothing until it is used.

### Signals

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 90 | `sigaction(sig, act, old)` | yes | `sa_mask`, `SA_NODEFER`, `SA_RESETHAND`, `SA_ONSTACK`. `SA_RESTART` is accepted, but calls are not restarted. `SA_SIGINFO` is not supported |
| 91 | `sigprocmask(how, set, old)` | yes | `SIGKILL` and `SIGSTOP` cannot be blocked |
| 92 | `sigpending(set)` | yes | |
| 93 | `sigsuspend(mask)` | yes | Always `EINTR`. The old mask comes back after the handler |
| 94 | `sigaltstack(ss, old)` | yes | |
| 95 | `pause()` | yes | |
| 96 | `sigreturn` | yes | Only the library's restorer calls it |
| 97 | `alarm(seconds)` | yes | Returns the seconds left on the old alarm |

Default actions are as POSIX says:

- **Ignored:** `SIGCHLD`, `SIGURG`, `SIGWINCH`.
- **Continue:** `SIGCONT`.
- **Stop:** `SIGSTOP`, `SIGTSTP`, `SIGTTIN`, `SIGTTOU`.
- **End the process:** everything else.

Faults become signals: a bad memory access is `SIGSEGV`, a division by zero
`SIGFPE`, and an invalid instruction `SIGILL`. A handler for one of these
runs, and if it returns, the instruction runs again. Writing to a pipe with
no reader sends `SIGPIPE`. When a child ends, its parent gets `SIGCHLD`.

A handler runs on the program's stack, below the red zone, or on the
`sigaltstack` with `SA_ONSTACK`. Its frame holds the restorer's address, the
signal mask to put back, and every register. `sigreturn` checks the frame
before it trusts it.

### Users

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 110-113 | `getuid`, `geteuid`, `getgid`, `getegid` | yes | |
| 114-117 | `setuid`, `seteuid`, `setgid`, `setegid` | yes | Root (euid 0) may set any id. Anyone else may only go back to the real id |

There are no accounts yet: every process starts as root, with umask 022.
Ids are kept per process and inherited by `fork`. `reboot` checks the
effective user id; file access does not check ids yet.

### Time and the system

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 130 | `uname(buf)` | yes | `inos`, `x86_64` |
| 131 | `gettimeofday(tv, tz)` | yes | UTC |
| 132 | `clock_gettime(clock, ts)` | yes | `CLOCK_REALTIME` (the CMOS clock at the first call, plus the TSC), `CLOCK_MONOTONIC` (the TSC), `CLOCK_PROCESS_CPUTIME_ID` and `CLOCK_THREAD_CPUTIME_ID` (the process's CPU time) |
| 133 | `clock_getres` | yes | |
| 134 | `clock_nanosleep` | partial | As `nanosleep`. Also takes `TIMER_ABSTIME` |
| 135 | `sysinfo(info)` | yes | Uptime, RAM, threads and CPUs |
| 136 | `getrandom(buf, n, flags)` | yes | RDRAND when the CPU has it. At most 256 bytes per call |
| 137 | `reboot(cmd)` | yes | `RB_AUTOBOOT` or `RB_POWER_OFF`, for root only |

### Networking

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 150-157 | `socket`, `bind`, `listen`, `accept`, `connect`, `sendto`, `recvfrom`, `socktimeout` | partial | Still in their step-51 forms: `socket(SOCKET_TCP or SOCKET_UDP)`, ports and `struct net_address` instead of `struct sockaddr_in`. They now go through the table and return `-errno` |

**Next:** the POSIX shapes (`socket(AF_INET, SOCK_STREAM, 0)`, `struct
sockaddr_in`, `send`, `recv`, `shutdown`, `getsockopt`, `setsockopt`,
`getsockname`, `getpeername`), Unix domain sockets and `socketpair`, and
then the rest of IPC: `shm_open`, `shm_unlink`, the `sem_` calls and
`eventfd`.

### inos's own calls

| # | Call | What it does |
| --- | --- | --- |
| 200 | `spawn` | Start a program with chosen standard files (see Processes) |
| 201-203 | `window`, `draw`, `event` | Windows on the desktop (`window_open`, `window_draw` and `window_event` in the library) |
| 204 | `vmstat` | Paging counters |
| 205 | `syscall_stats` | Calls, errors and TSC time for each call number |
| 240, 241 | `buggy_peek`, `buggy_call` | Deliberately unsafe calls, for the `exploit` demo (step 39) |

## Testing

- `run posixtest` exercises the calls above through the library.
- `proctest`, `sigtest`, `mmaptest` and `fattest` cover files, pipes, signals
  and paging.
- `make test` runs all of them in QEMU.
- `syscalls` in the shell shows what every program has called so far.
