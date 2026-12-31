# What the kernel checks on the way in

This is the audit of every place where something from a program reaches the kernel:
what comes in, what the kernel checks, what the audit found, and what is still open.
It was made at version 1.0 of the [ABI](abi.md).

The rule: **the kernel never trusts the desktop, the package manager or an application
launcher to enforce security on its behalf.** Everything they check, the kernel checks
again, or it does not count. A program can always skip the library and make the
`syscall` itself.

## The ways in

| Way in | What a program controls | What stands between |
| --- | --- | --- |
| System calls (`syscall`, `int 0x80`) | The number and six registers | `syscall_dispatch`: a number past the table, or without a function, gives `ENOSYS`. The rest is each call's own work, below |
| Page faults | The address, and when | `vm_fault`: only an address in one of the program's areas, with a right that this area has, gets a page. Else `SIGSEGV` |
| Other exceptions | When: division, bad instruction, breakpoint | A signal, or the end of the program. None is taken as the kernel's own fault, because `cs` says where it came from |
| The end of a signal handler (`sigreturn`) | Every byte of the saved registers and FPU state | `signal_return`: the segments are never taken from the frame, of the flags only the harmless ones; `rip` and `rsp` must be in the program's half; the FPU's reserved bits are cleared; only while a handler is running. The way out is `iretq`, never `sysret` |
| Starting a program (`execve`, `spawn`) | The whole file | `elf_load`: every offset, size and address in it, for overflow, overlap and range; no segment writable and executable; at most 16 of them. The same for the dynamic linker that it names, which the caller must be allowed to run ([shared-libraries.md](shared-libraries.md)). Set-user-id only where the mount allows it |
| An app's manifest | The text | `manifest.c`, in the kernel: what it does not understand gives no rights |
| `ioctl` | The request and what it points at | Only the terminal's requests; the structure is copied first |
| Files in `/dev` | What is written | `/dev/audio` and `/dev/volume` copy at most 64 KiB, and look at `DENY_SOUND`. No device gives a program the hardware's registers |
| Streams of sound | Samples, and a rate | At most 64 KiB is copied at once; the rate has limits, so no sum can overflow; the mixer reads only the kernel's copy. `DENY_SOUND` and `DENY_MICROPHONE` count when a stream is opened |
| Files in `/proc` | Nothing: they cannot be written | A user sees which programs run, as on most systems, but no addresses |
| A debugger (`ptrace`) | Another program's registers, memory and breakpoints | Only who has every right of that program already ([debugger.md](debugger.md#who-may)). Registers go through the same checks as in `sigreturn`; memory is reached through the program's own areas, never the kernel's half |
| A mapped file or shared memory | The bytes, at any time | The kernel copies before it looks, and never puts anything of its own in such pages |
| A descriptor from another program (channels, Unix sockets) | Which open file | It keeps the rights it was opened with. Channels and sockets cannot be passed on, so no two can keep each other alive |
| `futex` | The address | The word is read through `copy_from_user`; the queue is found by address space or physical page, so no program can wake another that it shares no memory with |
| `disk_crypt` | A key, and where the data is | `CAP_MOUNT`. The structure is copied once; the start and length must be inside the disk, and the sizes ones that exist. The kernel's copies of the key are wiped |
| The network card, USB, disks | What the other side sends | Not from programs: [network.md](network.md), [hardware.md](hardware.md), [storage.md](storage.md) |

| A kernel module (`module_load`) | The file, and when | `CAP_MODULES`; then the signature over the whole file, checked on the kernel's own copy, before a byte of it is believed ([modules.md](modules.md)). It becomes part of the kernel, so whoever has the key is trusted with everything |

There is no other: no shared page that the kernel reads from.

## What every call checks

| What | How |
| --- | --- |
| **Addresses** | A program's address is a `uint64_t` in the kernel, never a pointer. Only `kernel/mm/virtual/usercopy.c` turns one into a pointer: `copy_from_user`, `copy_to_user`, `copy_string_from_user`, `copy_in`, and the two for structures that grow. `make check-docs` fails when another file does |
| **Ranges** | `user_buffer_ok`: no wrap round, no end past the program's half, every page there and, for writing, writable. The memory map is locked until the copy is done, so no other thread can take the page away in between |
| **Lengths** | `read`, `write` and their kind do at most 64 KiB at once; everything else has a limit of its own (`PATH_MAX`, `ARG_MAX`, 64 descriptors for `poll`, 4096 bytes in a channel's message). A length is compared before it is added to anything |
| **Overflow** | Offsets and sums use `__builtin_add_overflow`, or a comparison with what is left |
| **Structures** | Copied whole, once, and only the copy is looked at. So a second thread cannot change a value after its check |
| **What goes out** | Structures are cleared first, so nothing of the kernel's stack goes with them |
| **Strings** | Copied up to a limit, page by page, and refused without a `'\0'` |
| **Descriptors** | `get_file`: all 64 bits, 0 to 63, and open. The call holds a reference until it ends, so that `close` in another thread does no harm |
| **Kinds** | A call for sockets on a file gives `ENOTSOCK`, and so on: `file->kind` is looked at before what hangs from it |
| **Answers** | The copy functions are `warn_unused_result`: the compiler complains when a call ignores one |

And the processor checks too. With SMAP and SMEP the kernel faults when it follows a program's address outside
`usercopy.c`, or runs a program's code. That ends the program, not the machine, and
counts in `kernel_faults` in `/proc/stat`.

## Rights, by kind of call

| Calls | Who may |
| --- | --- |
| Paths (`open`, `stat`, `rename`, `chmod` ...) | Search permission on every directory of the path, then the file's own mode and owner. In `vfs.c` and `perm.c`, for every call |
| Descriptors | Who has it. The rights were checked at `open`; `read` and `write` check how it was opened |
| `kill`, `setpriority`, `sched_setaffinity` | The same user, or `CAP_PROCESSES` |
| `setpgid` | Oneself or a child, in the same session, into a group of that session |
| `setuid` and its kind | Back to one's real id, or `CAP_USERS` |
| `mount`, `umount`, `disk_read`, `disk_write`, `disk_crypt`, `net_configure`, `net_renew`, `reboot`, `display_open`, `module_load`, `module_unload` | One capability each |
| Memory calls | Only one's own memory |
| `ptrace` | Who has all the rights of the other program already: the same user, or root with every capability; no app on another app ([debugger.md](debugger.md#who-may)) |
| Shared memory, channels and Unix sockets by name | The object's mode; for a channel anyone, and the server asks `channel_peer` who it is, and `channel_app` which app |
| `deny`, `capabilities` | Anyone, but only downwards |
| `log_write` | Anyone, but only as themselves |
| `log_read` | Anyone, for the system's messages and their own user's; all of them with `CAP_FILES` or `CAP_READ_FILES` ([logging.md](logging.md#who-sees-what)) |

What the desktop checks as well, such as which window may read the clipboard, is between
programs. The kernel does not know windows. It tells the desktop who is at the other end, and that cannot be
faked.

## What the audit found

All of these are repaired. "Shown" means that a test did it to the kernel before
the repair, and fails without it.

### Any user could stop the machine

| Fault | How | |
| --- | --- | --- |
| `stat` of a missing path with 60 directories overflowed the kernel's stack | To choose between `ENOENT` and `ENOTDIR`, `path_error` called itself for every directory | Shown: `calltest paths` |
| `write` at an offset near 2^63 to a file in `/tmp` never came back, holding the file system's lock | A loop doubled a size until it was big enough, and it overflowed to 0 | Shown: `calltest offsets` |
| A kill while a thread was being created freed it under the hands of its creator | A thread that had not run yet was ended at once | Shown: `fuzz` |
| A kill while a program waited for the disk inside a call freed it; the disk's interrupt then woke freed memory. A buffer could stay locked for ever | Only calls that were running, or waiting for the CPU, were left to finish | Shown: `fuzz` |

### A program could reach what is not its own

| Fault | How | |
| --- | --- | --- |
| A TCP `connect` that failed could free a connection slot that another program had by then, and so read or close that program's connection | Two threads in `connect` on one socket; the socket kept a bare number | Read in the code. A socket now holds a counted link |
| `setpgid` could join a group of another session, so that Ctrl+C in one's own terminal hit another user's programs | The session was not looked at | Shown: `calltest processes` |
| A terminal's keyboard buffer was read by two threads at once, giving bytes twice | No lock between threads of one program | Shown: `calltest stdin` |
| `execve` read past the end of a long program name | A copy of a fixed length | Read in the code |
| `st_dev` had bits of a kernel address, which helps against KASLR | It was made from a pointer | Read in the code; it is now a small number |

### Wrong answers to wrong arguments

| Fault | |
| --- | --- |
| `munmap`, `mprotect`, `mlock`, `msync` and `madvise` took ranges that wrap round, or go past the program's half | Shown |
| `mmap` took a file offset whose end overflows | Shown |
| `sigaltstack` took a stack that wraps round | Shown |
| `getpriority(2^32 + n)` answered about process n, and `kill` with a group past 32 bits hit another group | Shown |
| `alarm` with a huge number overflowed, and rang at once | Shown |
| `lseek` past the end of the number range was undefined behaviour | `EOVERFLOW` now |
| `write` gave `EFAULT` when the kernel had no memory | `ENOMEM` now |

### Lost and leaked

| Fault | |
| --- | --- |
| Two `bind` calls at once on a socket left a port taken by a freed socket | Shown |
| `fork` and `waitpid` in several threads lost children, or read a freed record | Shown |
| A failed `mmap`, or `shm_open` with no descriptor left, kept the object for ever | Shown |
| `MAP_SHARED` with `MAP_POPULATE` gave private pages; `mprotect` could lose what had been written to a shared file | Shown |
| `syscall_stats` copied to the program while it held a spinlock, and would have hung on a page that was not there | Read in the code |

## What is still open

None of these gives a program rights it should not have. They are known, and each is work of
its own.

- **No limit per user on the kernel's memory.** 64 descriptors per process with a full pipe
  each are 4 MiB, and a user may start many processes. The machine survives it (programs are killed when
  memory runs out), but another user's program may be the one that goes.
- **Work in proportion to a range.** `mprotect`, `madvise` and `vmstat` walk a range page by page, with that
  process's memory map locked. Over a few TiB of reserved memory that is seconds. Kills and other programs
  still get their turn.
- **Any user may bind any port**, also below 1024.
- **A mistake in a driver is a mistake in the kernel.** Drivers share its memory.
- Random calls and hostile arguments find what they reach. They prove nothing about what they do not:
  `fuzz` prints the calls that never worked in a run, which are those for root.

## How it is tested

| | |
| --- | --- |
| `run calltest` | One hostile thing after the other: every call that takes an address, with 5 kinds of bad ones; paths, offsets, ranges; and threads that race through one call. `man calltest` |
| `run fuzz [SECONDS [SEED]]` | Random calls as `nobody`: any numbers at all, calls that are nearly right on every kind of open file, and three threads at once. It looks at each result and each structure, and at `kernel_faults` ([security.md](security.md#a-system-call-fuzzer-item-72)) |
| `make unit` | The functions for structures that grow |
| `make check-docs` | No file but `usercopy.c` follows a program's address; the ABI is as recorded |
| `make UBSAN=1 selftest` | All of it in a kernel that reports undefined behaviour |

A new call belongs in the table of `user/tests/fuzz.c` (a letter for each argument), and in
that of `user/tests/calltest.c` if it takes an address.
