# The system call ABI: versions and rules

This page is the contract between the inos kernel and programs: what may change,
what may not, and how to add to it. [syscalls.md](syscalls.md) says what each
call does, and [syscall-table.md](syscall-table.md) lists them by number.

The contract covers the three headers that both sides are built from:
`include/inos/syscalls.h` (numbers), `errno.h` (errors) and `abi.h` (flags and
structures); the registers of a call; what is on the stack when a program
starts; and the time page. It does not cover how the kernel's own shell looks,
what is in `/proc` for people to read, or the text of messages.

## Versions

The ABI has a version, `INOS_ABI_MAJOR.INOS_ABI_MINOR` in `abi.h`. The table at the
end says which one is the newest.

- **Minor** goes up when something is added: a call, a flag, a field. A program
  built for 1.2 may use what came with 1.2; one built for 1.0 notices nothing.
- **Major** goes up when something that programs use changes or goes. Old programs
  would misread the kernel, so they do not start: the library compares its own major version
  with the kernel's before `main`, says so, and exits with 126.

The kernel's version is in the time page (`abi_version` in `struct inos_vdata`, as
`major << 16 | minor`), so it costs no system call. `abi_version()` in the library
gives it. It is 0 for a kernel that does not say.

To find out whether the kernel has a certain call, make the call and look for
`ENOSYS`. That is better than comparing versions, because it also works when a call was
taken into another kernel alone.

## A call

- The number is in `rax`, the arguments in `rdi`, `rsi`, `rdx`, `r10`, `r8`, `r9`. The result is in
  `rax`. The kernel overwrites `rcx` and `r11` and keeps every other register, the FPU's too.
- A result of 0 or more is success. -1 to -4095 is `-errno`, and always one that `errno.h`
  has. No other negative number comes back.
- An address is 64 bits. A length, an offset, and flags are 64 bits too. A descriptor given to `read`, `write`
  and the like is looked at in all 64 bits: anything but an open one is `EBADF`.
- Where the C library's function takes an `int`, the kernel may look at the low 32 bits only.
  So a program must not hide anything in the upper half, and the kernel may refuse it one day.
- Flags that the kernel does not know should give `EINVAL`. Older calls that ignore them stay
  as they are, because programs may pass such flags by now; a new call must refuse them.
- An argument that a call does not have is not looked at.

## Memory

- The kernel reads and writes a program's memory with the program's own rights. Where that is not
  possible, the call gives `EFAULT`. An address in the kernel's half is never possible, and
  neither is a range that goes past the end of the program's half or wraps round.
- A call that fails with `EFAULT` may have done part of its work. Where it would lose something that
  cannot be had again (a message, a descriptor), it looks at the buffers first.
- Each byte of the arguments is read once. If another thread changes them during a call, the call
  sees the old or the new value, but never checks one and uses the other.
- Strings end with a `'\0'`. A path has at most 127 characters before it (`PATH_MAX` 128), else
  `ENAMETOOLONG`.
- What the kernel fills in is filled in completely: no byte in it is left from the kernel's stack.

## Structures

Only types of a fixed size, or whose size is the same everywhere (`int`, `short`): a pointer is
a `uint64_t`. Fields are in their natural places, and new structures have no holes: name the space
(`uint32_t reserved;`), so that it can be used one day.

**A structure without a size never changes.** Those of version 1.0 are all of this kind, but for the
time page. When one needs another field, make a new structure and a new call.

**A new structure should be able to grow.** Its first field is `uint32_t size`, which the
program sets to `sizeof` it. Then:

1. Fields are only added at the end. None is ever moved, removed, or given another meaning.
2. **0 in a new field means what the call did before it had that field.**
3. The kernel knows the size it has now, and the size it had when it was published.
   - Smaller than the published one: `EINVAL`.
   - Smaller than the kernel's: the program is older. What it does not have counts as 0.
   - Bigger than the kernel's: the program is newer. If all that the kernel does not know is 0, nothing
     new was asked for, and the call works. Else `E2BIG`: the program can try again without it.
4. When the kernel fills one in, it writes what both know, sets `size` to how much that was, and
   touches nothing after that.
5. A `reserved` field that is not 0 gives `EINVAL`. So it can get a meaning later.

`copy_struct_from_user` and `copy_struct_to_user` (`kernel/mm/virtual/usercopy.h`) do rules 3 and 4.

**The time page** may grow at its end. What a kernel does not know is 0 there, because the rest of the page is.

## Numbers

- A call keeps its number for good. The number of a call that went away gives `ENOSYS`, and is not
  used again: a program that still makes the old call must not get something else. 201, 202, 203,
  206 and 207 are such numbers.
- The same goes for errors, signals, flags and `ioctl` requests.
- `DENY_ALL`, `CAP_ALL` and `CAP_MANAGE` stand for "all of these flags", so they gain a bit with each new
  flag, and never lose one.
- 240 and 241 are for deliberately broken calls in a demo build (`make DEMO_BUGS=1`). They are no part of the
  contract.

## How it is kept

`kernel/syscall/abi_check.c` has a `_Static_assert` for every number, constant, structure, and field: what it is, how
big it is, and where. The kernel is compiled with it. So a changed layout stops the
build, on the compiler's own word.

`make check-docs`, and so GitHub Actions, compares the headers with that record.

| You | Then |
| --- | --- |
| Add a call, a constant, or a structure | Run `make abi`: it adds them to the record and raises the minor version |
| Add a field to a structure that starts with `size` | The same |
| See "was 88 and is now 96" | Do not touch the record. Put it back, and add a new structure or call |
| Must break it | Raise `INOS_ABI_MAJOR`, set `INOS_ABI_MINOR` to 0, write here what broke, then run `make abi`: the record starts again |
| Merge two branches that both added something | Take either `kernel/syscall/abi_check.c` and minor version, and run `make abi` |

## What each version brought

| Version | |
| --- | --- |
| 1.0 | All that there was when the record began: 143 calls |
| 1.1 | `sched_setattr`, `sched_getattr` and `cpu_limit`, with `struct sched_attr`, the first structure that can grow; `SIGXCPU` |
| 1.2 | `log_write` and `log_read`, with `struct log_message`, `struct log_query` and `struct log_record` |
| 1.3 | `device_watch`, `audio_open` with `struct audio_format`, `audio_control` and `channel_app`; `DENY_MICROPHONE` |
| 1.4 | `RB_SLEEP` for `reboot` |
| 1.5 | `TIOCGPGRP`, `TIOCSPGRP` and `TOSTOP`; `nanosleep` ends for a handler |
| 1.6 | `ptrace` with `struct ptrace_event`, `struct ptrace_map` and `struct ptrace_regs` |
| 1.7 | The auxiliary vector (`AT_PHDR` ...) after a new program's environment |
| 1.8 | `mount_flags`, `disk_read`, `disk_write`, and `disk_crypt` with `struct disk_crypt` |
| 1.9 | `display_show` with `struct display_rect` |
| 1.10 | `display_draw` with `struct display_draw`, and `INPUT_SCREEN` |
