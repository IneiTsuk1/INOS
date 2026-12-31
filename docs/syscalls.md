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

[abi.md](abi.md) is the contract: which of this may change, how the ABI gets a new
version, and the rules for a new call or structure.

## Calling convention

System calls run with interrupts on, so a long one can be preempted like
user code. A signal or kill that comes during a call takes effect when the
call ends (or, for a sleeping call, when it is woken).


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

**Inside the kernel.** `syscall_dispatch` (`kernel/syscall/syscall.c`) looks the number
up in `table`, an array of `{ function, name }` indexed by the number. Every
call has the same shape, `int64_t sys_x(struct interrupt_frame *f)`, and
reads its arguments as `ARG1` to `ARG6`. A number with no entry returns
`-ENOSYS`. Numbers are grouped by subject, with room in each group, and are
never reused. The dispatcher also counts calls, errors and time per call,
per CPU. `syscall_stats()` reads those counts, and the shell's `syscalls`
command shows them.

The functions are in one file for each subsystem. The table names them all, so
it is still the one place that says which calls there are:

| File | Calls |
| --- | --- |
| `kernel/syscall/sys_proc.c` | starting and ending processes, priorities, limits, sessions, CPU affinity |
| `kernel/syscall/sys_sched.c` | scheduling classes and CPU limits |
| `kernel/syscall/sys_thread.c` | threads in programs, `futex` |
| `kernel/syscall/sys_memory.c` | `mmap` and its family |
| `kernel/syscall/sys_signal.c` | signals, `kill`, `alarm` |
| `kernel/syscall/sys_file.c` | open files: `read`, `write`, `lseek`, `dup`, `fcntl`, `poll` |
| `kernel/syscall/sys_fs.c` | paths, directories, modes and owners, `mount` |
| `kernel/syscall/sys_ipc.c` | pipes, shared memory objects, channels, `eventfd`, Unix sockets |
| `kernel/syscall/sys_net.c` | sockets, `ping`, the network's settings |
| `kernel/syscall/sys_device.c` | the display, terminals (`ioctl`, `openpty`) |
| `kernel/syscall/sys_security.c` | users, capabilities, `deny`, kernel modules |
| `kernel/syscall/sys_log.c` | the system log |
| `kernel/syscall/sys_trace.c` | `ptrace`, for debuggers |
| `kernel/syscall/sys_time.c` | clocks and sleeping, `uname`, `sysinfo`, `getrandom`, `reboot` |

`kernel/syscall/open_file.c` has what those on descriptors share: `struct open_file`, and
taking, giving and closing descriptors. A new call goes in its subsystem's file,
with a declaration in `kernel/syscall/syscall_internal.h` and a line in the table.

## Program start

The kernel starts a program at its ELF entry point. The stack is laid out
as the System V ABI says:

```
rsp -> argc
       argv[0] ... argv[argc-1], NULL
       envp[0] ... NULL
       the auxiliary vector: pairs of AT_ number and value, up to AT_NULL
       the strings
```

All of this must fit in one page (`ARG_MAX`, 4096 bytes), or `execve` fails
with `E2BIG`. `_start` (`user/start.c`) passes it to `__libc_start`, which
gives the first thread its pthread block (FS points at it, and `errno`
lives in it), sets `environ` and calls `main(argc, argv, envp)`. When
`main` returns, its result goes to `exit`.

The auxiliary vector is for the dynamic linker of programs with
[shared libraries](shared-libraries.md), which starts before them. `AT_SECURE` is 1
for a set-user-id program: it must not believe its environment.

**The time page.** Every program also has one read-only page at
`INOS_VDATA_ADDRESS` (`0x7FFFFFFFF000`, just above the highest stack):
`struct inos_vdata` in `abi.h`, with the TSC rate and the offset from
`CLOCK_MONOTONIC` to `CLOCK_REALTIME`, and the version of the ABI. The library's `clock_gettime` for
those two clocks, and `gettimeofday`, read it with `rdtsc` and make no
system call (about 156 TSC cycles instead of 1,722 under QEMU; `run
sysbench` measures both). The library also keeps `getpid`'s answer after
the first call, and `fork` clears it in the child.

The shell and `spawn` build `argv` by splitting the argument line at
spaces. `argv[0]` is the program's name.

## The calls

[syscall-table.md](syscall-table.md) lists them by number with the kernel
function that answers each. It is made from the source, and `make check-docs`
checks this page against it.

Status: **yes** means implemented, **partial** means implemented with the limit
given, **no** means not implemented yet. A call marked **no** has no table
entry, so it returns `ENOSYS`.

### Files and directories

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 0 | `read(fd, buf, n)` | yes | At most 64 KiB per call. Pipes and the terminal give short reads. A pipe gives up to all it holds at once |
| 1 | `write(fd, buf, n)` | yes | `O_APPEND` writes at the end as it is then, also when others add to the file at once. Up to `PIPE_BUF` (4096) bytes go into a pipe in one piece, or not yet (`EAGAIN` with `O_NONBLOCK`). A pipe with no reader gives `SIGPIPE`, then `EPIPE` |
| 2 | `open(path, flags, mode)` | yes | `O_RDONLY`, `O_WRONLY`, `O_RDWR`, `O_CREAT`, `O_EXCL`, `O_TRUNC`, `O_APPEND`, `O_DIRECTORY`, `O_CLOEXEC` and `O_NONBLOCK` (pipes) work. The file's mode must allow the access (`EACCES`); a new file belongs to the caller, with `mode` less the umask (FAT keeps no owners or modes) |
| 3 | `close(fd)` | yes | |
| 4 | `lseek(fd, off, whence)` | yes | Pipes, sockets and the terminal give `ESPIPE`. On a directory, only `SEEK_SET` works (for `rewinddir`) |
| 5, 7 | `stat`, `lstat` | yes | `lstat` does not follow a final symbolic link |
| 6 | `fstat(fd, st)` | yes | Pipes report `S_IFIFO`, terminals, windows and other channels `S_IFCHR`, sockets `S_IFSOCK` |
| 8 | `access(path, mode)` | yes | Checks with the real user and group ids, as POSIX says |
| 9, 10 | `dup`, `dup2` | yes | The new descriptor shares the offset and flags, and has `FD_CLOEXEC` clear |
| 11, 12 | `pipe`, `pipe2(fds, flags)` | yes | Each pipe holds 64 KiB. `pipe2` takes `O_CLOEXEC` and `O_NONBLOCK`. `run pipebench` measures one |
| 13 | `getdents(fd, buf, n)` | yes | Fills `buf` with `struct inos_dirent` records. `opendir` and `readdir` are built on it |
| 14, 15 | `mkdir`, `rmdir` | yes | `rmdir` of a directory that is not empty gives `ENOTEMPTY`. Making, deleting and renaming need write and search permission on the directory; in a sticky one (`/tmp`) only the entry's owner may delete it (`EPERM`) |
| 16 | `unlink(path)` | yes | A directory gives `EISDIR`: use `rmdir` |
| 17 | `rename(from, to)` | yes | Replaces an existing `to` of the same kind. Across file systems gives `EXDEV` |
| 18, 19, 20 | `link`, `symlink`, `readlink` | yes | On ext2. FAT32 has no links |
| 21, 22 | `chdir`, `getcwd` | yes | |
| 23 | `umask(mask)` | yes | Kept, inherited, and applied to new files and directories |
| 24-27 | `chmod`, `fchmod`, `chown`, `fchown` | yes | Only the owner or root may `chmod`. Only root may give a file away; its owner may change its group to their own. A change of owner drops set-user-id and set-group-id. On ext2 and tmpfs; FAT gives `EPERM` |
| 28 | `sync()` | yes | Writes what the block cache holds and empties the disks' own caches, before it returns |
| 29 | `fcntl(fd, cmd, arg)` | yes | `F_DUPFD`, `F_GETFD`, `F_SETFD`, `F_GETFL`, `F_SETFL` (`O_APPEND`, `O_NONBLOCK`). For shared memory, `F_ADD_SEALS` with `F_SEAL_SHRINK` (it can never get smaller: `ftruncate` gives `EPERM`) and `F_SEAL_SEAL` (no more seals), and `F_GET_SEALS` |
| 30 | `ftruncate(fd, len)` | partial | Shared memory: any size up to 256 MiB. A file: only 0 or its current size, else `ENOTSUP` |
| 31 | `poll(fds, n, timeout)` | yes | Up to 64 descriptors. `POLLIN`, `POLLOUT`, and `POLLERR`, `POLLHUP`, `POLLNVAL` always. Timeout in ms: 0 just looks, -1 waits for ever. A signal gives `EINTR`. Pipes, channels (and so windows) and sockets wake a poll at once; the keyboard is looked at every 10 ms. A pipe has `POLLOUT` with room for `PIPE_BUF` bytes. Files are always ready |
| 32 | `ioctl(fd, request, arg)` | partial | For terminals; anything else gives `ENOTTY`. `TCGETS` and `TCSETS` (`tcgetattr`, `tcsetattr`): on the text console only `ECHO` counts; a pseudo-terminal has `ICANON`, `ECHO`, `ECHONL`, `ISIG`, `ICRNL`, `OPOST` and `ONLCR`. `TIOCGWINSZ`: its size in characters. For pseudo-terminals also `TIOCSWINSZ` (sends `SIGWINCH`) and `TIOCSCTTY` (a session leader's group gets its signals), `TIOCGPGRP` and `TIOCSPGRP` (`tcgetpgrp`, `tcsetpgrp`: the group in the foreground). A program of another group gets `SIGTTIN` when it reads, and `SIGTTOU` when it changes the terminal, or writes with `TOSTOP` |
| 33 | `statvfs(path, st)` | yes | How full a file system is. `f_bavail` is `f_bfree`; `f_blocks` is 0 for one that does not count, such as `/proc`. FAT counts its free clusters the first time |
| 34, 35 | `mount(source, path, type)`, `umount(path)` | inos's own | Needs `CAP_MOUNT`, as root has (`EPERM`). `source` is a disk's name (`vda1`) or `tmpfs`; `type` may be `NULL`. `EBUSY` for a disk that is mounted, a place that is taken, or an unmount while files are open; `ENODEV`, `EINVAL` for no known file system. A disk that is not marked as inos's is mounted to read only ([storage.md](storage.md#whose-disk-it-is)) |
| 36 | `mount_flags(source, path, type, flags)` | inos's own | `mount` with a wish: `MOUNT_WRITE` (whoever's disk it is), `MOUNT_READ_ONLY`, or 0 for what `mount` does. `EROFS` for `MOUNT_WRITE` where inos can only read |
| 37, 38 | `disk_read(disk, sector, count, buffer)`, `disk_write(...)` | inos's own | The sectors (512 bytes) of a disk or partition themselves, at most `DISK_SECTORS_MAX` (128) at once; gives how many. Needs `CAP_MOUNT`. `EBUSY` for writing to a disk that is mounted, unlocked, or has a partition that is; `EINVAL` past its end; `EROFS`; `EIO` |
| 39 | `disk_crypt(request)` | inos's own | Open or close an encrypted disk whose key the caller has ([storage.md](storage.md#encrypted-disks)). `request` is a `struct disk_crypt`, which starts with its `size`; the kernel fills in `name`. Needs `CAP_MOUNT`. `EBUSY` if it is in use, `EINVAL` for a key or a place that cannot be |

A process can have 64 descriptors open (`RLIMIT_NOFILE`). Its threads share
them: a call that uses a descriptor holds a reference to its open file
until it returns, so another thread's `close` takes effect then.

### Processes

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 40 | `exit(code)` | yes | The files are closed before the parent hears of the end |
| 41 | `fork()` | yes | Copy-on-write: see below |
| 42 | `execve(path, argv, envp)` | yes | `path` is used exactly as given. The library's `execvp` and `execlp` look in `/bin`. Caught signals go back to `SIG_DFL`, and `FD_CLOEXEC` descriptors close |
| 43 | `waitpid(pid, status, options)` | yes | `pid` > 0, -1, 0 or < -1 (a process group). Options: `WNOHANG`, `WUNTRACED`, `WCONTINUED`. Status is in POSIX form (`WIFEXITED` ...) |
| 44, 45 | `getpid`, `getppid` | yes | `getppid` is 0 for a program the kernel's shell started, and for an orphan once its parent has ended |
| 46 | `kill(pid, sig)` | yes | `pid` 0 or < -1 sends to a process group. Signal 0 only checks that the process exists. Another user's process gives `EPERM` (root may signal any) |
| 47 | `sched_yield()` | yes | |
| 48 | `nanosleep(req, rem)` | yes | At least as long as asked, and woken on time: the CPU's local APIC timer is armed for the moment (one-shot, or TSC-deadline mode where the CPU has it), so 2 ms takes about 2.1 ms. A handler ends it: `EINTR`, and `rem` says how long was left. After a stop and `SIGCONT` it goes on until the time it had |
| 49, 50 | `getpriority`, `setpriority` | partial | `PRIO_PROCESS` only. Nice values run from -10 to 10 (others are clamped). Only root may set a negative one, or another user's |
| 51, 52 | `getrlimit`, `setrlimit` | partial | Kept for all limits. Enforced: `RLIMIT_CPU` (seconds: `SIGXCPU` each second over the soft limit, `SIGKILL` at the hard one), `RLIMIT_NOFILE`, `RLIMIT_DATA` (the heap) and `RLIMIT_AS` (all of `mmap` and the heap; the shell's `ulimit -v` sets it) |
| 53, 54 | `setsid`, `getsid` | yes | |
| 55, 56 | `setpgid`, `getpgid` | yes | The process group is also what Ctrl+C signals |
| 57, 58 | `sched_setaffinity(pid, size, mask)`, `sched_getaffinity` | yes | A bit per CPU (`cpu_set_t`, `CPU_SET` ... in `sched.h`); inos reads the first 8 bytes. `pid` 0 is the caller. A mask with no running CPU gives `EINVAL`. Kept across `fork` and `spawn`. The shell's `taskset` sets it too |
| 59 | `getcpu(cpu, node, 0)` | yes | The CPU the caller runs on now (`sched_getcpu` in the library). `node` is always 0 |
| 65, 66 | `sched_setattr(id, attr)`, `sched_getattr(id, attr)` | yes | A thread's class (`SCHED_NORMAL`, `SCHED_IDLE`, `SCHED_DEADLINE`), nice value and reservation; `id` 0 is the caller. Linux's idea, with a struct of our own (`struct sched_attr` in `abi.h`). `attr->size` is the caller's `sizeof`: what a longer struct has and the kernel does not know must be 0, or `E2BIG`. `SCHED_DEADLINE` promises `runtime_ns` in every `period_ns` (0.1 ms and more in 1 ms to 10 s); `EBUSY` if no CPU has that left. To reserve, or set a negative nice, needs `CAP_RESOURCES` (`EPERM`). `fork` passes on the idle class, not a reservation ([architecture.md](architecture.md#who-runs-first)) |
| 67 | `cpu_limit(pid, percent)` | yes | inos's own: the most CPU time a program may use, for all its threads together, in percent of one CPU. 0: no limit, -1: only ask. Returns the old one. To lift or raise one needs `CAP_RESOURCES`. Children get the same limit, each for itself |
| 200 | `spawn(request)` | yes | inos's own: start a program as a child, choosing its standard files. Wait for it with `waitpid`. A set-user-id program runs as its owner, as with `execve`. A priority above normal, and above the caller's own, needs `CAP_RESOURCES` (`EPERM`) |

**Threads.** A program can run several threads (`pthread.h`):

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 60 | `thread_spawn(entry, stack, arg, tls, tid_addr)` | yes | inos's own (Linux uses `clone`). A new thread in this process runs `entry(arg)` on `stack`, with FS at `tls`. The kernel writes its id to `tid_addr` before it starts, and 0 when it ends, then wakes the futex there (`pthread_join` waits on it) |
| 61 | `thread_exit()` | yes | Ends this thread only. In the first thread it waits for the others, then the process exits with 0 |
| 62 | `gettid()` | yes | The thread's own id. The first thread's is the process id |
| 63 | `set_tls(addr)` | yes | This thread's FS base (`arch_prctl(ARCH_SET_FS)` on Linux) |
| 64 | `futex(addr, op, value, timeout)` | partial | `FUTEX_WAIT` (sleep while `*addr == value`, up to `timeout`) and `FUTEX_WAKE` (wake up to `value`). In `MAP_SHARED` memory, one word is one futex for every program that maps it; `FUTEX_PRIVATE_FLAG` says only our own threads use it, which is quicker |

The threads share the process: its address space and memory map, its
descriptors, signal handlers, working directory, ids, limits and children.
Each has its own registers, stack, FS base (and so `errno`), signal mask and
pending signals. In the kernel each is a `struct thread`; the first thread's
record holds the process, and the others point at it with `owner`.

- `exit` in any thread ends them all with its code. A crash in one, an
  unhandled signal, or a kill ends them all too. When `main` returns, the
  other threads end.
- `kill(pid, sig)` goes to the first thread, which runs the handler.
- `fork` in a thread copies the process with that one thread, as POSIX
  says. `execve` from the first thread ends the others first; from another
  thread it gives `EBUSY`.
- One thread at a time changes the memory map or takes a page fault (a
  mutex per process), and unmapping sends the other CPUs a TLB shootdown.
  When two touch the same new page at once, the second finds it mapped and
  goes on. Swap takes the same mutex before it takes a program's pages.
- `SIGSTOP` stops only the thread that takes it (the first one), and
  `alarm` belongs to the process.

The library has `pthread_create`, `pthread_join`, `pthread_exit`,
`pthread_self`, mutexes and condition variables, on futexes, and its
`malloc` takes a lock. Not yet: thread attributes, detached threads,
cancellation, thread-specific keys and `pthread_atfork`. `run threadtest`
checks all of it.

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
| 70 | `mmap(addr, len, prot, flags, fd, off)` | yes | `MAP_PRIVATE` or `MAP_SHARED`, plus `MAP_ANONYMOUS`, `MAP_FIXED`, `MAP_POPULATE` and `MAP_HUGETLB` (2 MiB pages where they fit). `addr` without `MAP_FIXED` is a hint; without one, mappings of 2 MiB or more are 2 MiB aligned. `MAP_SHARED` of a file or a `shm_open` object maps the object's own pages, so every mapping sees the same bytes; what is written goes back to the file at `msync`, `munmap`, `exec` and exit. Past `RLIMIT_AS`: `ENOMEM`. `PROT_EXEC` only for a private mapping of a file, and never with `PROT_WRITE`: `EACCES` ([memory.md](memory.md)) |
| 71 | `munmap(addr, len)` | yes | Can split a region. Unmapping nothing is not an error |
| 72 | `mprotect(addr, len, prot)` | yes | For `mmap` regions and the program's own segments. `PROT_NONE` pages stay mapped but out of reach. Gives `ENOMEM` if part of the range is not mapped, and `EACCES` for `PROT_WRITE` on a `MAP_SHARED` region whose descriptor was not open for writing. Also `EACCES`: memory that is not executable cannot become it, nor can executable memory become writable |
| 73 | `brk(end)` | yes | Returns the new end, or the old one if it cannot move (as Linux does). `brk` and `sbrk` in the library. The heap starts at a random place (ASLR) and grows to 256 MiB |
| 74, 75 | `mlock`, `munlock` | yes | `mlock` maps the range now and keeps it out of swap. Locking part of the heap or stack keeps the whole process in RAM |
| 76 | `msync` | yes | Writes back what shared file mappings in the range wrote |
| 77 | `madvise` | yes | `MADV_DONTNEED` drops the private pages, which read back as zero (or from the file). `MADV_WILLNEED` maps the pages now. `MADV_HUGEPAGE` and `MADV_NOHUGEPAGE` choose 2 MiB pages for later faults (with the shell's `hugepages madvise`, the default). `MADV_PAGEOUT` writes the private pages to swap now, if swap is on. Other advice is accepted |
| 204 | `vmstat(stats)` | yes | inos's own: page faults, image pages, copy-on-write copies, 2 MiB pages, resident pages, pages in swap and swap-ins |

Pages are mapped on first touch (demand paging), so a 64 MiB `mmap` costs
nothing until it is used. A program that touches more than there is gets
`SIGKILL` (exit code 137); the rest of the system goes on.

**Swap.** With `swapon PATH [MiB]` in the shell, pages of programs go to a
swap file when free memory falls below 2 MiB: private 4 KiB pages (heap,
stack, private mappings), recently used ones last; never shared, locked or
2 MiB pages. Programs with threads too: whoever needs memory holds the
other program's `vm_mutex` while it takes the pages, and only if it is free
(waiting for it could deadlock). A program with one thread must be out of its system
calls and page faults (`in_syscall`, `in_fault`), as one that computes is. A page in swap is a non-present entry with `PTE_SWAP` (bit 11)
and its slot number. `fork` shares slots; whichever process touches the page
first reads its own copy back.

**ASLR.** Programs are position independent (`-fPIE`, linked with
`-static -pie`): the kernel loads each at a random base, and `_start`
applies its own `R_X86_64_RELATIVE` relocations. The heap, the `mmap` area
and the stack start at random places too.

### Signals

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 90 | `sigaction(sig, act, old)` | yes | `sa_mask`, `SA_NODEFER`, `SA_RESETHAND`, `SA_ONSTACK`. `SA_RESTART`: see below. The library's `signal` sets it. `SA_SIGINFO` is not supported |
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
- **Stop:** `SIGSTOP`, `SIGTSTP`, `SIGTTIN`, `SIGTTOU`: all threads of the program. The last three do
  nothing to a process group that no parent could continue (an orphaned one).
- **End the process:** everything else.

Faults become signals: a bad memory access is `SIGSEGV`, a division by zero
`SIGFPE`, and an invalid instruction `SIGILL`. A handler for one of these
runs, and if it returns, the instruction runs again. Writing to a pipe with
no reader sends `SIGPIPE`. When a child ends, its parent gets `SIGCHLD`.

A handler runs on the program's stack, below the red zone, or on the
`sigaltstack` with `SA_ONSTACK`. Its frame holds the restorer's address, the
signal mask to put back, and every register. `sigreturn` checks the frame
before it trusts it.

**A signal during a call.** A call that waits and has done nothing yet
gives `EINTR` when a handler runs. With `SA_RESTART` on that handler, it is
made again instead: the kernel sets the program back to its `syscall`
instruction before the handler runs. If no handler ran (the program was
stopped and went on), it is always made again. A `read` or `write` that
moved some bytes returns their count.

- **Made again:** `read`, `write`, `waitpid`, `futex`, and the accept,
  connect, send and receive calls of sockets, Unix sockets and channels.
- **Never after a handler:** `poll`, `pause`, `sigsuspend`, and a call with
  a time limit (`futex` with a timeout, a socket with `socktimeout`), which
  would wait its whole time again.

So a program that wants a signal to end its `read` must use `sigaction`
without `SA_RESTART`, not `signal`.

### Users

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 110-113 | `getuid`, `geteuid`, `getgid`, `getegid` | yes | |
| 114-117 | `setuid`, `seteuid`, `setgid`, `setegid` | yes | Root (`CAP_USERS`) may set any id. Anyone else may only go back to the real id |
| 118 | `capabilities(what, caps)` | inos's own | What root may do, in parts (`CAP_` bits in `abi.h`, [security.md](security.md#capabilities)). `CAPS_NOW`: which the process has. `CAPS_LIMIT`: never again any but `caps`, nor may its children; gives what is left. `CAPS_KEEP`: still have `caps` without being root; `EPERM` for one it does not have. The library has `caps_now`, `caps_limit` and `caps_keep` (`caps.h`) |

Ids are kept per process and inherited by `fork` and `spawn`. The kernel
shell and what it starts run as root, with umask 022; `/bin/login` and
`/bin/su` change to another user. `execve` of a set-user-id file sets the
effective user id to its owner (set-group-id: the group). Files, `kill`,
`setpriority`, `sched_setaffinity` and `reboot` check the effective ids,
`access` the real ones. [security.md](security.md) has the rules and the
accounts.

### Time and the system

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 130 | `uname(buf)` | yes | `inos`, `x86_64` |
| 131 | `gettimeofday(tv, tz)` | yes | UTC |
| 132 | `clock_gettime(clock, ts)` | yes | `CLOCK_REALTIME` (the CMOS clock at boot, plus the TSC), `CLOCK_MONOTONIC` (the TSC), `CLOCK_PROCESS_CPUTIME_ID` and `CLOCK_THREAD_CPUTIME_ID` (the calling thread's CPU time). The library reads the first two from the time page, with no call |
| 133 | `clock_getres` | yes | |
| 134 | `clock_nanosleep` | partial | As `nanosleep`. Also takes `TIMER_ABSTIME` |
| 135 | `sysinfo(info)` | yes | Uptime, RAM, threads and CPUs |
| 136 | `getrandom(buf, n, flags)` | yes | The kernel's generator, good enough for keys ([security.md](security.md#random-numbers)). At most 256 bytes per call |
| 137 | `reboot(cmd)` | yes | `RB_AUTOBOOT` or `RB_POWER_OFF`, with `CAP_POWER`, as root has. inos adds `RB_SOON_OFF` and `RB_SOON_RESTART`: only announce it, so that the screen shows a picture when the desktop goes. `RB_SLEEP`: sleep until somebody wakes the machine ([power.md](power.md)), then 0; `EBUSY` if it sleeps already or a program could not be stopped |
| 138 | `log_write(message)` | inos's own | One message for the system log ([logging.md](logging.md)): a `struct log_message`. The kernel adds who and when. `EINVAL` for an empty text, one over `LOG_TEXT_MAX`, or a level or flag that does not exist; `EAGAIN` after too many in a short time |
| 139 | `log_read(query)` | inos's own | The messages from number `from` on that the caller may see, as many `struct log_record`s as fit in `room` (at least `LOG_RECORD_MAX`). Returns the bytes, 0 if there are no more, and sets `from` to where to go on. Never waits |

### Shared memory

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 180 | `shm_open(name, flags, mode)` | yes | `O_RDWR` or `O_RDONLY`, with `O_CREAT`, `O_EXCL` and `O_TRUNC`. The object belongs to who made it, with `mode` less the umask, and the mode must allow the access (`EACCES`), as for a file. The descriptor has `FD_CLOEXEC` set. Size it with `ftruncate` (up to 256 MiB), map it with `mmap(MAP_SHARED)`. `fstat` gives its size; `read` and `write` give `EINVAL` |
| 181 | `shm_unlink(name)` | yes | For its owner, root, and the process that made it (`EACCES`). The name goes at once; the memory when its last mapping and descriptor do |
| 182 | `channel_listen(name)` | inos's own | A descriptor on which channels to `name` (a `/` and up to 30 characters) arrive. `EADDRINUSE` if the name is taken; closing it frees the name |
| 183 | `channel_connect(name)` | inos's own | A new channel to whoever listens; it can be sent on at once. `ECONNREFUSED` if nobody does, `EAGAIN` with 16 waiting |
| 184 | `channel_accept(listener)` | inos's own | The server's end of the next channel |
| 185 | `channel_send(channel, data, length, fd)` | inos's own | One message of 1 to 4096 bytes, kept whole and in order. With `fd` >= 0 it carries that open file (a file, a pipe end, shared memory or an eventfd; not a channel or a Unix socket). Waits with 64 unread, or `EAGAIN` with `O_NONBLOCK`. `EPIPE` (no signal) once the other end is closed |
| 186 | `channel_receive(channel, buffer, size, &fd)` | inos's own | The next message's length, or 0 once the other end is closed. `fd` is a new descriptor for the file it carried, or -1. `EMSGSIZE` if `size` is too small: the message stays |
| 187 | `channel_peer(channel, &peer)` | inos's own | Who has the other end: process id, user, group, the rights it gave up (`denied`) and the capabilities it had (`caps`), from the kernel |
| 188 | `openpty(fds)` | inos's own | A pseudo-terminal: `fds[0]` is the master (what is typed, and what to show), `fds[1]` the slave (a terminal for programs). The master reads 0 once every slave descriptor is closed; when the master closes, the group gets `SIGHUP`, and the slave reads 0 and gives `EIO` for writes |

Channel descriptors have `FD_CLOEXEC` set, and work with `poll`.

The shell's `shm` lists the objects and the shared file mappings.

### Unix sockets, eventfd and semaphores

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 189 | `eventfd(count, flags)` | yes | A counter behind a descriptor. `write` adds a `uint64_t`; `read` gives it and sets it to 0, waiting while it is 0. `EFD_SEMAPHORE`: `read` gives 1 and takes 1 off. `EFD_NONBLOCK`, `EFD_CLOEXEC`. Works with `poll` |
| 190 | `socketpair(AF_UNIX, type, 0, fds)` | yes | Two connected sockets: `SOCK_STREAM`, `SOCK_SEQPACKET` or `SOCK_DGRAM`, with `SOCK_NONBLOCK` and `SOCK_CLOEXEC` |
| 191 | `unix_socket(type)` | inos's own | `SOCK_STREAM` (bytes) or `SOCK_SEQPACKET` (whole messages, up to 64 KiB) |
| 192 | `unix_bind(s, path)` | inos's own | Needs the rights to make a file there, but no file appears: the name goes when the socket closes. `EADDRINUSE` if it is taken |
| 193, 194 | `unix_listen(s, backlog)`, `unix_accept(s, flags)` | inos's own | At most 64 may wait |
| 195 | `unix_connect(s, path)` | inos's own | Needs write permission by the server's umask when it bound (`EACCES`). `ECONNREFUSED` if nobody listens, `EPROTOTYPE` for another type. Waits while the backlog is full, or `EAGAIN` with `O_NONBLOCK` |
| 196, 197 | `unix_send`, `unix_receive` | inos's own | As `write` and `read`, with `MSG_DONTWAIT`, `MSG_PEEK`, `MSG_NOSIGNAL`, and an open file that goes along (a file, pipe, shared memory or eventfd; not a socket or channel, so no two can keep each other alive) |
| 198 | `unix_shutdown(s, how)` | inos's own | `SHUT_RD`, `SHUT_WR`, `SHUT_RDWR` |
| 199 | `unix_peer(s, &peer)` | inos's own | Who made the other end: process id, user, group, the rights it gave up and the capabilities it had |

`read`, `write`, `poll`, `dup` and `O_NONBLOCK` work on all of them. Writing
to an end nobody reads gives `EPIPE` and `SIGPIPE`. The calls have their own
names (`sys/un.h`) because `socket`, `bind` and the rest still belong to the
network calls below.

Semaphores (`semaphore.h`) are in the library, on futexes: `sem_init`,
`sem_wait`, `sem_trywait`, `sem_timedwait`, `sem_post`, `sem_getvalue`, and
`sem_open`, `sem_close`, `sem_unlink` for ones with a name, which live in
shared memory (180). They make a system call only when a thread has to wait
or be woken.

### Networking

| # | Call | Status | Notes |
| --- | --- | --- | --- |
| 150-157 | `socket`, `bind`, `listen`, `accept`, `connect`, `sendto`, `recvfrom`, `socktimeout` | partial | Still in their step-51 forms: `socket(SOCKET_TCP or SOCKET_UDP)`, ports and `struct net_address` (IPv4 or IPv6) instead of `struct sockaddr_in`. `O_NONBLOCK` and `poll` work ([network.md](network.md)) |
| 158 | `ping(ip, ms, &ttl)` | inos's own | One ICMP echo: the round trip in microseconds. `ETIMEDOUT` after `ms` (at most 5000), `ENODEV` without a card, `ENOTCONN` without an address, `EPERM` for an app without the network |
| 159 | `net_renew()` | inos's own | Ask DHCP for an address again. Needs `CAP_NETWORK`, as root has |
| 160, 161 | `setsockopt`, `getsockopt` | partial | `SO_BROADCAST`, `SO_ERROR`, `SO_TYPE`, `TCP_NODELAY`; every value is an `int`. Others give `ENOPROTOOPT` |
| 162 | `shutdown(s, how)` | partial | `SHUT_WR` and `SHUT_RDWR` end our side. `SHUT_RD` alone gives `EOPNOTSUPP` |
| 163, 164 | `getsockname`, `getpeername` | partial | With `struct net_address` |
| 165 | `ping_address(&to, ms, &ttl)` | inos's own | `ping`, for IPv6 too |
| 166 | `net_configure(&setup)` | inos's own | A fixed IPv4 address, or DHCP. Needs `CAP_NETWORK`. `EINVAL` if the address, netmask and gateway do not fit together |

**Next:** the POSIX shapes (`socket(AF_INET, SOCK_STREAM, 0)`, `struct
sockaddr_in`, `send`, `recv`), and then `AF_UNIX` under those names too.

### inos's own calls

Numbers 201-203, 206 and 207 were windows, when the desktop was in the kernel.
They give `ENOSYS`, and will not be used again.

| # | Call | What it does |
| --- | --- | --- |
| 200 | `spawn` | Start a program with chosen standard files (see Processes) |
| 208 | `display_open` | Take the screen, keyboard and mouse, for a display server ([gui.md](gui.md)). Needs `CAP_DISPLAY`, as root has; `EBUSY` while another program, such as the desktop, has them. `mmap(MAP_SHARED)` the descriptor to draw, `read` or `poll` it for `struct input_event`, close it (or end) to bring the console back |
| 211 | `display_info` | A display's size and where the pointer is, for a program that was given the descriptor |
| 209 | `display_present` | Show part of the display's picture (x, y, width, height; cut to the screen) |
| 220 | `display_show` | Show several parts of it at once (`struct display_rect`, 1 to `DISPLAY_SHOW_MAX`): a whole frame, which a graphics card shows in one piece ([graphics.md](graphics.md)). `EINVAL` for another number |
| 221 | `display_draw` | Have the graphics card draw (`struct display_draw`, 1 to `DISPLAY_DRAW_MAX` commands, in order): pictures that it keeps, colours, and glass ([graphics.md](graphics.md#drawing-by-the-card)). `ENOTSUP`: no card can, so draw in the display's picture. `EINVAL` for a command that makes no sense: those before it are done. `ENOMEM`: too many pixels in all pictures. `EIO`: the card failed, and what was on the screen is lost |
| 210 | `display_cursor` | Move the pointer, or hide it |
| 212 | `deny(what, flags)` | Give up rights for good (`DENY_` bits in `abi.h`): this program and all that it starts, or with `DENY_AT_EXEC` only from the next `execve` or `spawn` on. A program in an app's folder starts without what its manifest does not ask for. Returns all that is given up by now, so `deny(0, 0)` asks ([apps.md](apps.md#permissions)) |
| 213 | `module_load(path)` | Add a signed module to the kernel ([modules.md](modules.md)). Needs `CAP_MODULES`. `EKEYREJECTED` without a good signature, `ENOEXEC` if it was built for another kernel, `EEXIST` if it is loaded |
| 214 | `module_unload(name)` | Take it out. Needs `CAP_MODULES`. `ENOENT` if there is none, `EBUSY` if it has to stay |
| 215 | `device_watch()` | A descriptor that `poll` finds readable once `/proc/devices` is another than at the last `read` of it, which gives the number of the change (a `uint64_t`) |
| 216 | `audio_open(&format)` | A stream of sound, for `write` (`AUDIO_PLAY`) or `read` (`AUDIO_RECORD`), at `rate` (4000 to 192000) frames a second of one or two 16-bit samples. `EACCES` for an app without the permission `sound` or `microphone`, `ENODEV` without a card or microphone, `EMFILE` after 8 in one program, `EBUSY` after 32 in all |
| 217 | `audio_control(stream, command, value)` | `AUDIO_DRAIN`: wait until all was heard. `AUDIO_DROP`: forget what was not heard, or not read. `AUDIO_PAUSE`: 1 or 0. `AUDIO_VOLUME`: 0 to 100. `AUDIO_QUEUED`: gives the frames that wait. `AUDIO_LOST`: gives how often it ran dry, or how many frames nobody read. `EIO` if the card failed |
| 218 | `channel_app(channel, buffer, size)` | For who accepted: the folder of the app (`/apps/calculator`) that connected, or an empty text if it was none. The length, or `ERANGE` |
| 219 | `ptrace(request, id, address, data, length)` | Watch another program: its registers, memory, breakpoints and signals ([debugger.md](debugger.md)). `EPERM` without all of its rights, `ESRCH` for a program that the caller does not watch, `EBUSY` while it runs |
| 204 | `vmstat` | Paging counters |
| 205 | `syscall_stats` | Calls, errors and TSC time for each call number |
| 240, 241 | `buggy_peek`, `buggy_call` | Deliberately unsafe calls, for the `exploit` demo (step 39). Only in a kernel built with `make DEMO_BUGS=1`; otherwise `-ENOSYS` |

## Testing

- `run calltest` passes hostile addresses, paths, offsets and ranges, and `run fuzz` random ones
  ([syscall-audit.md](syscall-audit.md)).
- `run posixtest` exercises the calls above through the library, and
  `run threadtest` the threads.
- `debugtest` covers `ptrace` and `/bin/debug`.
- `proctest`, `sigtest`, `mmaptest` and `fattest` cover files, pipes, signals
  and paging.
- `run ipcstress [SECONDS [SEED]]` has many programs and threads use channels, pipes, signals and
  shared memory at once, and checks that nothing is lost, mixed up, or left behind.
- `run ipctest` covers calls that start again after a signal, `eventfd`, semaphores and Unix sockets.
- `run threadtest swap` (after `swapon`) checks swap with threads.
- `run calltest disks` covers `disk_read`, `disk_write` and `disk_crypt`.
- `run admintest` covers `statvfs`, `mount`, `umount`, `ping`, `net_renew` and `net_configure`.
- `run nettest` covers the sockets.
- `run logtest` covers the system log.
- `run schedtest` covers the scheduling classes, reservations and CPU limits.
- `make test` runs all of them in QEMU.
- `syscalls` in the shell shows what every program has called so far.
