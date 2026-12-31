# Security and robustness

This covers review items 71 to 75: users and permissions, a system call
fuzzer, stack canaries in programs, the exploit demo's bugs behind a
switch, and kernel address space layout randomisation (KASLR). And
[capabilities](#capabilities), which split what root may do into parts.

## Users and permissions (item 71)

### The rules

Every process has a real and an effective user id and group id. A file
has an owner, a group and a mode: `rwx` bits for the owner, the group and
everyone else, plus set-user-id, set-group-id and sticky. `kernel/security/perm.c`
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
  priority (a negative nice, also for a child with `spawn`) or reboot.
- Shared memory (`shm_open`) has an owner and a mode too, and they are checked as a file's
  are. Its owner, root and the process that made it may remove the name.
- Root (effective user 0) passes every check, except that it cannot run a
  file with no `x` bit at all. That is what it has the
  [capabilities](#capabilities) for, and it can give them up.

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
glibc and `openssl passwd -5`. `user/lib/libc/crypt.c` follows Ulrich Drepper's
specification and gives its published test vectors.

The root disk comes with three accounts:

| User | Id | Password | Home |
| --- | --- | --- | --- |
| `root` | 0 | `root` | `/root` (0700) |
| `guest` | 1000 | `guest` | `/home/guest` |
| `nobody` | 65534 | locked | `/` |

Change them in Settings, Accounts, or with `passwd` (as root: `run passwd root`). They are there so
the system can be tried; they are not secrets.

### Programs

| Program | What it does |
| --- | --- |
| `login [USER]` | Ask for the password and start the user's shell as them. Root only |
| `su [-c CMD] [USER]` | Become USER (root if none): a shell, or one command. Set-user-id root |
| `passwd [-l] [USER]` | Change your password (the old one first), or as root anyone's; `-l` locks |
| `adduser NAME [FULL NAME]` | As root: a new account with the next free id from 1000, a group of its own and `/home/NAME`, locked until `passwd NAME` |
| `deluser [-r] NAME` | As root: remove a person's account, if no program of theirs runs. `-r` deletes their files; without it they go to `/home/NAME.old`, which only root can open, so that the next user with that number does not get them |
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
asks for. The kernel reads the manifest itself when the program starts, whoever starts it, and
a program cannot get back what it gave up ([apps.md](apps.md#permissions)).

### What it does not do yet

- Supplementary groups: a process has one group.
- FAT32 has no owners: everything on it belongs to root, mode 0755/0644,
  so only root may write there. tmpfs and ext2 keep owners and modes.
- The kernel shell's own commands (`cat`, `rm`, `edit` ...) are root's.
  To work as a user, use `login`, then the programs in `/bin`.
- Sockets: any user may bind any port.

## Capabilities

Root's power is in eleven parts. No check in the kernel asks "is this root?": each asks for
the one capability (`CAP_` in `include/inos/abi.h`) that the action needs.

| Capability | `caps` calls it | What needs it |
| --- | --- | --- |
| `CAP_FILES` | `files` | Reading, changing and deleting every file and shared memory, whoever owns it; giving a file away |
| `CAP_READ_FILES` | `read-files` | Only reading them, and searching every directory |
| `CAP_USERS` | `users` | `setuid`, `setgid` and the like, to anyone |
| `CAP_PROCESSES` | `processes` | Signals to, and the priority and CPUs of, other users' programs |
| `CAP_RESOURCES` | `resources` | A priority above normal, a CPU reservation, and a higher hard or CPU limit |
| `CAP_MOUNT` | `mount` | `mount`, `umount`; `disk_read`, `disk_write` and `disk_crypt`: the disks themselves, and so every file on them ([storage.md](storage.md#encrypted-disks)) |
| `CAP_NETWORK` | `network` | `net_configure`, `net_renew` |
| `CAP_POWER` | `power` | `reboot` |
| `CAP_DISPLAY` | `display` | `display_open`; and the desktop lets it manage another user's windows |
| `CAP_SERVICES` | `services` | init does what it asks: services, restart, power off |
| `CAP_MODULES` | `modules` | `module_load`, `module_unload`: only signed modules, also with it ([modules.md](modules.md)) |

### The rules

- Root has all of them, any other user none.
- `caps_limit(caps)` gives up the others for good, for the program and all that it starts.
- `caps_keep(caps)` lets a program that has them still have them once it is not root.
  Without that, `setuid` to another user leaves them all behind.
- **Root without `CAP_FILES` owns nothing**, not even root's own files: it has what everyone has.
  Without `CAP_PROCESSES` it signals only its own children. Otherwise "root without
  power" could write `/etc/shadow`, or stop init, by being user 0.
- A set-user-id file does not count for a program that can never have all of them again.
  It would run as root with something missing, and might not notice.
- `deny` (what an app does without) also takes the six that are about the machine: `mount`, `network`,
  `power`, `display`, `services` and `modules`.
- `channel_peer` and `unix_peer` say what the other end had (`caps`). init and the desktop decide by that,
  not by the user id. The kernel fills it in, so a program cannot lie.

`CAP_FILES` and `CAP_USERS` are each worth nearly all of root: who can change every file can change
`/bin/su`, and who can become anyone can become root. Give them away only if you must.

`kernel/security/caps.c` works out what a process has, `kernel/security/perm.c` applies it to files, and system call 118
(`capabilities`) changes it.

### Who has less

| Program | What is left |
| --- | --- |
| `httpd` | Nothing: once it has port 80 it is the user `nobody`, and may only read what everyone may, and use the network. So a file in `/www` must be readable by everyone |
| `passwd` | `files`, to write `/etc/shadow` |
| `greeter` (the login screen) | `read-files`, to check a password, and `display` |

`init`, `session`, `login` and `su` have all of them, because what they start may be root's.

### Trying it

```
run caps                                     # what a program started here may do
run caps list                                # every program that runs
run caps run -l none cat /etc/shadow         # root, but: Permission denied
run caps run -l read-files cat /etc/shadow   # only this
run caps run -u nobody -k network -l network dhcp
```

`/proc/caps` has a line for each program: id, user, what it has, the most it can ever have, what it gave up
with `deny` (all three in hex), and its name.

A service can start with less in `/etc/services`:
`NAME = boot /bin/caps run -u nobody -l none PROGRAM`.

`run captest` (self-test) tries every capability alone, as root and as `nobody`, and checks that it opens its own doors and no others.

### What it does not do yet

- A file cannot say which capabilities its program gets, as on Linux: a set-user-id program starts with
  all of them, and gives up what it does not need.
- Manifests cannot ask for capabilities. An app that needs root for one action asks for root's password
  ([apps.md](apps.md#what-only-root-may-do-from-a-window)).
- Capabilities are for a whole process, not for one file or one other program.

## A system call fuzzer (item 72)

`fuzz [SECONDS [SEED [FIRST LAST]]]` makes random system calls. They come from children that drop
to the user `nobody` first, in `/tmp/fuzz`, with their standard files on `/dev/null`, so they can harm
neither the disk nor the console. Each makes up to 2000 calls. The seed says what kind of child it is:

| One in four | Makes |
| --- | --- |
| Random | Calls of any number with arguments chosen to hurt: 0, -1, huge numbers, single bits, page sizes, addresses in a buffer and just past its end, in the kernel, and nowhere |
| Shaped (two in four) | Calls that are nearly right. A table says what each argument is, and one in sixteen is wrong. The child starts with an open file of every kind, so that the calls get past the first checks |
| With threads | The same by three threads that share the files, the memory and the arguments, so that these change under a call. A signal also ends their waits |

What must hold:

- The kernel stays up, and has as much memory at the end as before (1 MiB is allowed).
- Each result is 0 or more, or an error that `errno.h` has.
- No structure that the kernel fills in has one of its addresses in it.
- The kernel made no mistake that only ended the program: it counts those in `kernel_faults` in `/proc/stat`.
- A killed child is gone within ten seconds.

If one does not, `fuzz` prints the child's seed and the last eight calls of each thread. A child that crashes itself (a
random `munmap` will) is no failure; one that is stuck for half a second is killed. The seed repeats a run, though with threads
not in the same order. FIRST and LAST limit it to a range of call numbers.

`exit`, `fork` and `execve` are left out, because they would end, multiply or replace the child; each ends
with an `execve`.

[syscall-audit.md](syscall-audit.md) lists what it found when it learnt to do all this. When it was new it
found three other kernel bugs, also repaired:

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
- Objects depend on the `Makefile` and the file in `mk/` with their rule, so a change of flags rebuilds them.

The boot log and `aslr` (the kernel shell is root's) say where the kernel
is. Programs cannot learn it.

## Random numbers

`kernel/security/random.c` makes every random number of the kernel and of programs (`getrandom`): addresses, stack canaries,
port numbers, password salts, and the keys of `https` ([tls.md](tls.md)).

- **How:** ChaCha20 with a secret key of 32 bytes. Each request also replaces the key, so that who reads
  the kernel's memory cannot work out earlier numbers.
- **Where the key comes from:** SHA-256 over all of these. One that is bad or known does no harm to the others.
  - The CPU's own numbers (RDSEED, or RDRAND), at boot and about once a minute.
  - At boot, 3072 readings of the TSC against the HPET or the ACPI PM timer. How long one takes varies in the last
    digits. Eight that differ count as one bit, which is meant to be careful; it was not measured on real hardware.
  - The moments when interrupts come. These are not counted.
- **Strong** means 256 bits were counted. Before `random_gather`, early in the boot and long before the first program,
  a CPU without RDRAND has only weak ones: the first CPUs' stack canaries and the heap's secret. If there is no good source at
  all, the kernel says so in the log.

`random` in the kernel's shell shows the sources.

## Devices

What a device says is checked like what a program says, and with an IOMMU a device reaches
only the memory it was given: see [hardware.md](hardware.md), "Devices are not trusted" and
what follows it.

## Signed modules and Secure Boot

The kernel only takes modules that are signed with its own key
([modules.md](modules.md)), and `make secure.iso` builds an image that a PC with
UEFI Secure Boot checks from the first step on ([secure-boot.md](secure-boot.md)).

## Trying it in QEMU

```
make run TESTS=1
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
run calltest
aslr                            # where the kernel is this time
run exploit read                # no demo bugs; make DEMO_BUGS=1 run for them
```
