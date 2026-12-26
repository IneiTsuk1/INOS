# Security and robustness

This covers review items 71 to 75: users and permissions, a system call
fuzzer, stack canaries in programs, the exploit demo's bugs behind a
switch, and kernel address space layout randomisation (KASLR).

## Users and permissions (item 71)

### The rules

Every process has a real and an effective user id and group id. A file
has an owner, a group and a mode: `rwx` bits for the owner, the group and
everyone else, plus set-user-id, set-group-id and sticky. `src/perm.c`
holds the rules, and the system calls apply them:

- To open a file, its mode must allow reading or writing (or both) for
  whichever of owner, group and other the process is. `O_TRUNC` needs
  write.
- Passing through a directory needs its `x` bit. The VFS checks this for
  every directory on a path (`walk` in `vfs.c`), so `stat`, `open` and
  everything else fail with `EACCES` past a directory that does not allow it.
- Making, deleting or renaming a name needs write and search permission on
  its directory. In a sticky directory such as `/tmp`, only the owner of an
  entry (or of the directory) may delete or rename it.
- Running a program needs its `x` bit (`execve`, `spawn`). A set-user-id
  program runs with its owner as the effective user: that is how `su` and
  `passwd` work.
- Only a file's owner may `chmod` it. Only root may give a file to someone
  else; the owner may change its group to their own. A change of owner
  clears set-user-id and set-group-id. On a USB stick they do not count: anyone
  could have made it.
- New files and directories belong to their creator, with the mode asked
  for less the umask.
- `kill`, `setpriority` and `sched_setaffinity` need the target to be the
  caller's own (same real or effective user). Only root may raise a
  priority (a negative nice) or reboot.
- Shared memory (`shm_open`) has an owner and a mode too, and they are checked as a file's
  are. Its owner, root and the process that made it may remove the name.
- Root (effective user 0) passes every check, except that it cannot run a
  file with no `x` bit at all.

`access()` uses the real ids, so a set-user-id program can ask what its
caller could do.

### Where the ids come from

The kernel shell is the machine's root console: it, and every program it
starts with `run`, runs as root, as before this change. A program that
starts another (with `fork`, `spawn` or `execve`) passes on its ids and
umask. So nothing changes for existing programs and tests.

`login` (in the kernel shell, or `run login`) asks for a user name and
password and starts that user's shell as them. Three wrong tries end it,
and each wrong one waits a second. Inside, `su` switches to another user
(root by default) after asking for that user's password, and `exit`
returns.

The desktop asks for a name and password too, and runs as the user who logged
in ([session.md](session.md)).

### Accounts

| File | Who may read it | What it holds |
| --- | --- | --- |
| `/etc/passwd` | everyone | `name:x:uid:gid:full name:home:shell` |
| `/etc/group` | everyone | `name:x:gid:members` |
| `/etc/shadow` | root (mode 0600) | `name:hash:...`; a hash starting with `!` or `*` locks the account |

Hashes are SHA-256-crypt (`$5$salt$...`, 5000 rounds), the same method as
glibc and `openssl passwd -5`. `user/lib/crypt.c` follows Ulrich Drepper's
specification and gives its published test vectors.

The root disk comes with three accounts:

| User | Id | Password | Home |
| --- | --- | --- | --- |
| `root` | 0 | `root` | `/root` (0700) |
| `guest` | 1000 | `guest` | `/home/guest` |
| `nobody` | 65534 | locked | `/` |

Change them with `passwd` (as root: `run passwd root`). They are there so
the system can be tried; they are not secrets.

### Programs

| Program | What it does |
| --- | --- |
| `login [USER]` | Ask for the password and start the user's shell as them. Root only |
| `su [-c CMD] [USER]` | Become USER (root if none): a shell, or one command. Set-user-id root |
| `passwd [-l] [USER]` | Change your password (the old one first), or as root anyone's; `-l` locks |
| `adduser NAME [FULL NAME]` | As root: a new account with the next free id from 1000, a group of its own and `/home/NAME`, locked until `passwd NAME` |
| `id [-u\|-g [-n]] [USER]`, `whoami` | Who you are |
| `chmod MODE FILE...` | Octal (`4755`) or symbolic (`u+x`, `go-w`, `a=r`) |
| `chown USER[:GROUP] FILE...` | By name or number |

`ls -l` shows owners and groups by name, and `s`/`t` for the extra bits.
The C library has `pwd.h`, `grp.h`, `shadow.h`, `crypt.h` and `termios.h`
(`tcsetattr` turns echo off for passwords).

### The disk image

`mke2fs -d` copies files with the builder's own user id and umask. After
it, `tools/disk_owners.py` writes a `debugfs` script that gives everything
to root with modes 0755 and 0644, and sets the exceptions: `/etc/shadow`
0600, `/bin/su` and `/bin/passwd` 4755, `/root` 0700, `/home/guest` owned
by guest, and `/tmp` 1777. `debugfs` comes with `mke2fs` (e2fsprogs);
`make DEBUGFS=/path/to/debugfs` if it is elsewhere.

### Apps

Installed apps run with less than their user may do: only what their manifest
asks for. The kernel keeps the limits, and a program cannot get back what it gave up
([apps.md](apps.md#permissions)).

### What it does not do yet

- Supplementary groups: a process has one group.
- FAT32 has no owners: everything on it belongs to root, mode 0755/0644,
  so only root may write there. tmpfs and ext2 keep owners and modes.
- The kernel shell's own commands (`cat`, `rm`, `edit` ...) are root's.
  To work as a user, use `login`, then the programs in `/bin`.
- Sockets: any user may bind any port.

## A system call fuzzer (item 72)

`fuzz [SECONDS [SEED [FIRST LAST]]]` calls random system calls with
arguments chosen to hurt: 0, -1, huge numbers, single bits, page sizes,
pointers into a real buffer and just past its end, kernel addresses,
non-canonical ones, the time page, real and odd paths, small descriptors.
It skips only `exit`, `fork` and `execve`, which would end, multiply or
replace it.

The calls come from children that drop to the user `nobody` first, in
`/tmp/fuzz`, with their standard files on `/dev/null`, so they can harm
neither the disk nor the console. Each makes up to 2000 calls. One that
blocks for more than 0.3 s (in `pause`, a long sleep, a futex) is killed
and the next starts. A child may crash itself (a random `munmap` or
`sigreturn`); the kernel must not. At the end, `fuzz` compares the free
memory with before, after deleting what the children left in `/tmp/fuzz`;
more than 1 MiB gone is a failure. The seed is printed, so a run can be
repeated; FIRST and LAST limit it to a range of call numbers, to find
which call a problem comes from.

The self-test runs it for 10 seconds. While it was being written it found
three kernel bugs, now fixed:

- `pipe()` given a bad address freed the pipe but not its 64 KiB buffer:
  a fuzzing run used up all memory in seconds.
- `poll()` borrowed a reference to each file it looked at and gave them
  back only at the end of the call, but a call may borrow only four. With
  five or more descriptors, the fifth was reported as not open (`POLLNVAL`);
  a long wait on a socket did the same after four rounds. `posixtest` now
  checks eight at once.
- The vmmouse driver's backdoor call let the hypervisor change `ESI` and
  `EDI` without telling the compiler. Once the kernel was position
  independent, a mouse click wrote through a pointer cut to 32 bits (the
  desktop test found that one).

## Stack canaries in programs (item 73)

Programs are built with `-fstack-protector-strong`: a function with an
array keeps a copy of a guard value next to its return address and checks
it before returning. The guard is the global `__stack_chk_guard`
(`-mstack-protector-guard=global`; the kernel's own canary is in `gs`).
`_start` fills it from `getrandom` before anything else runs, with its low
byte zero, so a string overflow cannot copy or print past it. A failed
check prints `*** stack smashing detected ***` and ends the program with
`SIGABRT`. `ssptest` overruns a buffer in a child and checks all of this,
and that `execve` gives a new guard.

## The exploit demo's bugs (item 74)

`SYS_BUGGY_PEEK` and `SYS_BUGGY_CALL` (step 39) read and call any pointer
a program gives them. They are only built with `make DEMO_BUGS=1`;
otherwise their numbers return `ENOSYS` like any unused one, and
`exploit` says how to get them. Changing the setting rebuilds
`syscall.c` (`build/demo_bugs.flag`).

## Kernel ASLR (item 75)

The kernel is built position independent (`-fPIE`, linked with `-pie`),
so Limine can load it anywhere in the top 2 GiB and fix up its pointers
(963 `R_X86_64_RELATIVE` entries in `.rela.dyn`). `limine.conf` says
`kaslr: yes`. Limine picks a new 4 KiB-aligned place on every boot, and
moves the direct map of RAM too.

What had to change:

- `CFLAGS`: `-fPIE -fvisibility=hidden` instead of `-fno-pie
  -mcmodel=kernel`; `LDFLAGS`: `-pie --no-dynamic-linker -z text`.
- `linker.ld` keeps `.dynamic` (in its own `PT_DYNAMIC`), `.rela.dyn` and
  `.got`.
- The interrupt stub table in `interrupts.asm` moved from `.rodata` to
  `.data.rel.ro`, since its addresses are fixed up at load time.
- `ksyms` moves every symbol by the distance Limine moved the kernel, so
  the profiler and crash reports still name functions.
- 2 MiB pages of the direct map are only used where its virtual address
  is 2 MiB-aligned too.
- Objects now depend on the `Makefile`, so a change of flags rebuilds them.

The boot log and `aslr` (the kernel shell is root's) say where the kernel
is. Programs cannot learn it.

## Signed modules and Secure Boot

The kernel only takes modules that are signed with its own key
([modules.md](modules.md)), and `make secure.iso` builds an image that a PC with
UEFI Secure Boot checks from the first step on ([secure-boot.md](secure-boot.md)).

## Trying it in QEMU

```
make run
run permtest                    # what the guest user may and may not do
login guest                     # password: guest
id                              # uid=1000(guest) gid=1000(guest)
cat /etc/shadow                 # Permission denied
touch /bin/x                    # Permission denied
su -c id                        # password: root; uid=0(root) ...
passwd                          # change guest's password
exit                            # back to the kernel shell
run ls -l /bin/su /etc          # owners, and the s bit
run ssptest
run fuzz 30
aslr                            # where the kernel is this time
run exploit read                # no demo bugs; make DEMO_BUGS=1 run for them
```
