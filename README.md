# inos

A small hobby operating system for 64-bit x86 PCs, written from scratch in C
and assembly. It boots with [Limine](https://github.com/Limine-Bootloader/Limine),
runs on every CPU, has its own file systems, network stack and shell, and ends
in a graphical desktop where user programs can open windows.

![The inos desktop in QEMU: the top bar, the dock, Files, the calculator and a terminal](docs/desktop.png)

This is the finished code of the last step (step 56, "Let programs open
windows") of the **Build your own OS** guide on the OSDev learning site. Every
part of it is explained step by step there.

[docs/architecture.md](docs/architecture.md) shows how the parts fit together.

## What it can do

| Area | What is in it |
| --- | --- |
| Boot and CPU | Limine boot (BIOS and UEFI), GDT/TSS, IDT, exceptions, NMIs, SMP on all CPUs |
| Memory | Buddy page allocator with per-CPU page caches, its own 4-level page tables, kernel heap with slab caches, guarded kernel stacks, SMEP/SMAP, PCIDs, TLB shootdowns, demand paging and `mmap` for programs |
| Interrupts and time | Local APIC timer on each CPU, calibrated against the HPET or the ACPI PM timer, I/O APIC routing, MSI and MSI-X, interrupt balancing, RTC clock |
| Tasks | Kernel threads, preemptive scheduling with a run queue per CPU, sleep, spinlocks and mutexes |
| Programs | User mode, ELF programs loaded from disk, each with its own address space; a table-driven system call layer with POSIX-style calls and error numbers ([docs/syscalls.md](docs/syscalls.md)): `fork` with copy-on-write, `execve` with `argv` and `envp`, `waitpid`, `mmap`/`mprotect`/`brk`, pipes, `poll`, `sigaction` with masks, stop and continue, job control in terminal windows, `/bin/debug` with breakpoints and line-by-line steps ([docs/debugger.md](docs/debugger.md)), threads with futexes, floating point (each thread's x87, SSE and AVX state is saved); a C library with the standard and POSIX headers, buffered `FILE`s, exact floating-point `printf`, `strtod`, `scanf` and maths; a POSIX-style `/bin/sh` whose pipelines really run at once; the usual tools (`ls`, `grep`, `sort`, `cp` ...) as programs; Lua 5.4 ([docs/userland.md](docs/userland.md)); and shared libraries with `dlopen` for programs that want them ([docs/shared-libraries.md](docs/shared-libraries.md)) |
| Storage | Block devices for IDE (DMA), virtio-blk, AHCI (NCQ) and NVMe (a queue per CPU) disks with queued requests and MSI-X, sectors of 512 bytes to 4 KiB, MBR and GPT partitions, retries and read-only after disk errors; a block cache with read-ahead and write-back, whose pages mapped files share; read/write ext2 (with ext3's journal), FAT32 (long names) and exFAT, read-only ext4 and NTFS; other systems' disks are left as they are unless you allow changes; encrypted disks (LUKS); tmpfs at `/tmp`, `/proc`; a virtual file system with a lock per mount and per file, `mount`/`umount`, clean/dirty marks checked at boot ([docs/storage.md](docs/storage.md)); file descriptors, tar |
| Shell | Line editing and history, pipes whose commands run at once, redirection, variables, `man`, a full-screen text editor |
| Security | Users and groups with ext2 permissions checked on every path, `login`, `su` and `passwd` with SHA-256-crypt hashes in `/etc/shadow`, set-user-id programs, capabilities that split root's power into parts, a versioned system call ABI ([docs/abi.md](docs/abi.md)), an audit of every way into the kernel ([docs/syscall-audit.md](docs/syscall-audit.md)) and a system call fuzzer in the self-test, stack canaries in the kernel and in programs, SMEP/SMAP, ASLR for programs and for the kernel itself (KASLR) ([docs/security.md](docs/security.md)); kernel modules that load only if they are signed ([docs/modules.md](docs/modules.md)), and an image for UEFI Secure Boot ([docs/secure-boot.md](docs/secure-boot.md)); no page both writable and executable, an owner for every page, a guard page under every kernel stack ([docs/memory.md](docs/memory.md)) |
| Apps | A file manager, a text editor, an image viewer, a calculator, a system monitor, a log viewer, a web browser (`https` and `http`) and an application manager; apps are packages with a manifest, icon and permissions that the kernel enforces, installed with `app` or by a double click ([docs/apps.md](docs/apps.md)); signed packages, catalogues, dependencies and upgrades that happen completely or not at all ([docs/packages.md](docs/packages.md)) |
| Sessions | `/bin/init` runs the background services in the order they need each other and starts crashed ones again; a login screen, a desktop that runs as the user, startup programs, and programs that close before the machine goes off ([docs/session.md](docs/session.md)); one system log for the kernel, services and apps, kept on the disk ([docs/logging.md](docs/logging.md)) |
| Power | `shutdown` switches the machine off through ACPI (S5), the ACPI power button does the same, and `reboot` uses the ACPI reset register; both sync the disks first. Sleep from the launcher or with `shutdown -s`, until a key, a mouse button or the power button wakes the machine; the speed of Intel and AMD CPUs follows the work ([docs/power.md](docs/power.md)) |
| Devices | USB through xHCI (keyboards, mice, sticks as block devices), also behind hubs, plugged in and pulled out at any time, Intel HD Audio, on which several programs can play and record at once, one list of all devices that programs can watch for changes ([docs/app-api.md](docs/app-api.md)), a console on the serial port ([docs/hardware.md](docs/hardware.md)), one framework that starts, stops and keeps account of every driver, also of drivers in modules ([docs/drivers.md](docs/drivers.md)) |
| Network | e1000e driver with two receive queues and checksums done by the card, a loopback interface, ARP, IPv4, IPv6 (neighbour discovery, SLAAC), ICMP (ping), UDP, DHCP with renewal or a fixed address, DNS, TCP with window scaling, SACK, timestamps and congestion control, non-blocking sockets with `poll`, a web server for many clients at once with a load generator ([docs/network.md](docs/network.md)) |
| Graphics | A driver for QEMU's virtio graphics card, which draws the pointer and shows whole frames at once ([docs/graphics.md](docs/graphics.md)), or else a write-combining framebuffer; back-buffered drawing, the Spleen 8x16 font, smooth text in DejaVu Sans at any size, UTF-8, light and dark themes, a mouse pointer (QEMU's absolute pointer, or PS/2), BMP pictures with alpha, a desktop that is a program itself: a display server in user space that redraws only what changed, windows that can be moved, resized by any edge, maximised, snapped to halves and quarters, spread over four workspaces and minimised to a dock, a launcher with search, whose pixels programs share with it, a terminal window on a pseudo-terminal, and a small toolkit (buttons, text, lists, menus, sliders, dialogs for files and questions) a clipboard, and drag and drop between programs ([docs/desktop.md](docs/desktop.md), [docs/gui.md](docs/gui.md)) |

## Build and run

You need Linux (WSL on Windows works) with these tools:

```bash
sudo apt install build-essential clang lld nasm xorriso qemu-system-x86 git curl dosfstools mtools e2fsprogs openssl
```

(and `libclang-rt-18-dev`, or the one of your clang's version, for `make unit`).

Then, from this folder:

```bash
./get-deps.sh   # once: downloads Limine, limine.h, the fonts and Lua's source
make run        # builds the kernel, the programs and both disks, then starts QEMU
```

If `mke2fs` is not found, run `make MKE2FS=/sbin/mke2fs run` (`debugfs`,
which sets the disk's owners, is then taken from the same folder).

The kernel's log also goes to the terminal you started it from (serial port).
[docs/building.md](docs/building.md) has the other things that can be built, and the options.

## Try it

inos boots to a login screen. Log in as `guest` (password `guest`) or `root`
(password `root`); [docs/session.md](docs/session.md) says how to skip that, and
how to choose the programs that start with the desktop. Click INOS at the top left, or press the Windows
key, for the launcher: type to search for a program, or for Log out, Sleep, Restart and Shut down.
[docs/desktop.md](docs/desktop.md) says how to add a program to it, and
[docs/gui-api.md](docs/gui-api.md) how to write one with a window, and
[docs/app-api.md](docs/app-api.md) how it plays sound, keeps its settings and more.

If the desktop does not start, press a key in the first two seconds and pick
`INOS (recovery mode)`: the kernel's messages and root's shell on the whole
screen. `recovery` there lists the repairs. inos goes there by itself when it
finds no root file system.

On the desktop:

- Nothing needs a command line, but there is one: Terminal in the launcher (or Ctrl+Alt+T) opens a shell, `/bin/sh`: `ls /bin` lists the
  programs. Pipelines such as `ls /bin | sort -r | head -n 3`, `if`, `for`,
  functions and `$(...)` work, and so do history, Tab and Ctrl+R.
- Drag windows by their title bars, resize
  them by any edge or corner, minimise them with `_` and bring them
  back from the dock at the bottom. `windows` lists them (and can move,
  resize, minimise and raise them), `windows bench` measures the graphics, `windows stats` shows the frame rate
  and draw time.
- What you put in the `Desktop` folder of your home shows on the wallpaper, with your
  home and your trash. Double-click it, drag it, or use the right button.
- The button at the top right (or Windows+A) opens quick settings: dark colours,
  quiet, the volume and the notifications. Windows+I opens Settings: how it
  looks, which app opens what, accounts and passwords, and more.

The kernel has a shell too, with many more commands. It is on the screen in
recovery mode, and always on the serial port, which is the terminal
that you started QEMU from. At its `root:/home>` prompt:

- `help` lists every command, and `man COMMAND` explains one. The longer pages are
  text files in `/man` (`root/man` here), and `man` shows them in `/bin/sh` too.
- `desktop` starts the login screen, or ends it and the desktop. `desktop root`
  starts the desktop as root. `service` lists what runs in the background. `paint`, `view` and `gfx balls`
  need the whole screen, so end it first.
- `view /pictures/sunset.bmp` shows a picture, `paint` lets you draw with the
  mouse, `gfx balls` measures the frame rate.
- `ping 10.0.2.2`, `host` and `fetch` use the network, and so do the programs `run nslookup` and `run get`. `run netstat`, `run ifconfig` and `run arp` show how it is, and
  `run netbench` (on the test disk, below) how fast. After `service start httpd` the web
  server on port 80 is reachable from your PC at <http://localhost:8080>.
- `ls`, `cat`, `edit`, `tar` and friends work on the ext2 disk at `/`, the
  FAT32 disk at `/fat` (long names too), the RAM disk at `/tmp`, and other
  disks at `/mnt/NAME`. `cat /proc/meminfo` and `ls /proc` show the
  kernel's state. `disk` lists the disks and partitions, `mount` the file
  systems; `mount vda1 /mnt/x` and `umount /mnt/x` add and take them
  away, and `sync` puts every change on the disks now. Disks that are not
  marked as inos's can only be read, unless you ask for more ([docs/storage.md](docs/storage.md#whose-disk-it-is)).
- Tests and benchmarks (`run sysbench`, `run mmaptest` and other programs of `user/tests`) are on a disk of
  their own: `make run TESTS=1` starts inos with it.
- With that disk, `run spin` and Ctrl+C: Ctrl+C sends SIGINT to the program and everything
  it started. `run sigtest catch` catches it; the fourth Ctrl+C sends
  SIGKILL. `kill -15 ID` sends a signal by number.
- `run sh` starts the user-space shell: pipelines such as
  `ls /bin | sort -r | head -n 3` run their programs at once, and it
  has `if`, `for`, `while`, `case`, functions and `$(...)`. `run lua`
  starts Lua. In the kernel shell, `run seq 100 | run grep 5 | run wc -l`
  also runs the three programs at once.
- `login guest` (password `guest`) starts a shell as the user guest, who
  may not read `/etc/shadow` or change `/bin`; `su` (password `root`)
  becomes root, `passwd` changes a password, `exit` returns. The kernel
  shell itself is the machine's root console.
- `shutdown` turns the machine (and QEMU) off.
- `make run-hw` adds a USB keyboard, mouse and stick and a sound card:
  `usb` lists them, the stick is at `/mnt/usb0p1`, and
  `run play /sounds/tone.wav` plays a tone. You can also type commands in
  the terminal QEMU was started from (the serial port).

## Writing programs

Each `user/commands/NAME.c` becomes `/bin/NAME`, and starts at
`main(int argc, char **argv, char **envp)`. Include `libc.h` (in `user/lib`)
for the whole C library, or the POSIX headers one by one. Only what a
program uses is linked into it. Programs never use system call numbers:
the library wraps every call, and a failed call returns -1 with `errno`
set.

| Headers | What they have |
| --- | --- |
| `unistd.h`, `fcntl.h`, `sys/stat.h`, `dirent.h`, `poll.h` | `open`, `read`, `write`, `close`, `lseek`, `stat`, `lstat`, `fstat`, `access`, `dup`, `dup2`, `pipe`, `pipe2`, `poll`, `fcntl`, `mkdir`, `rmdir`, `unlink`, `rename`, `link`, `symlink`, `readlink`, `chdir`, `getcwd`, `umask`, `opendir`, `readdir` |
| `unistd.h`, `sys/wait.h`, `sys/resource.h` | `fork`, `execve` and the other `exec` functions, `wait`, `waitpid`, `getpid`, `getppid`, `setsid`, `setpgid`, ids, `getrlimit`, `setpriority` |
| `sys/mman.h`, `unistd.h` | `mmap`, `munmap`, `mprotect`, `mlock`, `msync`, `madvise`, `brk`, `sbrk` |
| `pthread.h` | `pthread_create`, `pthread_join`, `pthread_exit`, `pthread_self`, mutexes, condition variables, `gettid`, `futex` |
| `semaphore.h`, `sys/eventfd.h`, `sys/un.h` | `sem_wait`, `sem_post`, `sem_open` and the other semaphores, `eventfd`, `socketpair`, Unix sockets (`unix_socket`, `unix_bind`, `unix_connect` ...) |
| `signal.h` | `sigaction`, `signal`, `kill`, `raise`, `sigprocmask`, `sigpending`, `sigsuspend`, `sigaltstack`, `pause`, `alarm` |
| `time.h`, `sys/time.h`, `sys/utsname.h`, `sys/sysinfo.h`, `sys/random.h` | `clock_gettime`, `nanosleep`, `gettimeofday`, `time`, `uname`, `sysinfo`, `getrandom` |
| `stdio.h`, `stdlib.h`, `string.h`, `ctype.h` | buffered `FILE`s (`fopen`, `fgets`, `getline`, `fprintf`, `fseek`, `popen`, `tmpfile`), `printf` with `%f %e %g %a`, `scanf`, `strtod`, `qsort`, `bsearch`, `system`, `atexit`, `getenv`, strings |
| `math.h`, `setjmp.h`, `time.h`, `locale.h`, `assert.h`, `fnmatch.h` | `sqrt`, `pow`, `exp`, `log`, trigonometry; `setjmp`/`longjmp`; `gmtime`, `mktime`, `strftime`, `clock`; the "C" locale; `getopt`; shell wildcards |
| `audio.h`, `device.h`, `storage.h`, `netinfo.h`, `machine.h`, `power.h`, `settings.h`, `files.h` | One interface for each kind of device, and what else an app asks of the system ([docs/app-api.md](docs/app-api.md)) |
| `inos.h` | inos's own: `spawn` (start a program with chosen standard files), windows, `vmstat`, `syscall_stats`, and the sockets ([docs/network.md](docs/network.md)) |

[docs/syscalls.md](docs/syscalls.md) describes the ABI: the registers, the
numbers, the error convention, the start-up stack, and what each call does
and does not do yet. The `syscalls` shell command shows how often programs
made each call and what it cost.

[docs/gui.md](docs/gui.md) is the plan for the desktop: a display server and
a desktop environment that are programs, not part of the kernel.

`posixtest`, `ipctest`, `ipcstress`, `threadtest`, `proctest`, `sigtest`, `debugtest`, `dltest`, `libctest`, `stdiotest`, `fputest`, `mmaptest` and `fattest` show them in use
(the self-test runs them all). [docs/userland.md](docs/userland.md) describes the C library's
choices (stdout stays unbuffered unless a program asks), the shell and the tools.

## Self-test

```bash
make test
```

builds `test.iso`, which boots the same kernel with `selftest` on its
command line. Instead of waiting for the keyboard, the shell runs each line
of [`root/tests/selftest.sh`](root/tests/selftest.sh) (files, FAT32 reading
and writing, every disk driver and partition table, mounts, tmpfs, /proc,
disk errors, user programs, processes, signals, IPC and the desktop under load, the C library, demand
paging, tar, the network, the block cache and benchmarks), prints
`selftest: PASS` or `FAIL` on the serial port, and ends QEMU through its
`isa-debug-exit` device. It runs on copies of the disks, takes a minute or two,
and needs no window. The log is kept in `build/test.log`. GitHub Actions runs
it on every push and pull request (`.github/workflows/selftest.yml`).
Besides the two IDE disks it attaches a virtio-blk disk (MBR), a SATA disk
on the q35 machine's AHCI controller (GPT) and an NVMe disk (no table),
two disks with 4 KiB sectors (NVMe with ext3, virtio-blk with FAT32), a USB stick (MBR) on an xHCI controller with a USB keyboard and mouse, and
an HD Audio card, the disks made by `tools/make_disk.py` (Python 3).
Afterwards `make test` checks the FAT32 and ext2 disks the test wrote to
with `fsck.fat` and `e2fsck`, checks that the sound QEMU recorded holds both test tones
(`tests/check_audio.py`), and runs `tests/hwtest.py`, which boots the normal
shell and drives it from outside: typing over the serial port and on the
USB keyboard, moving the USB mouse, pressing the ACPI power button,
rebooting through the reset register, and using the desktop with the mouse
and keys (typing into and clicking a toolkit window, resizing it by its
corners and edges, minimising and restoring from the dock), checking what reaches
the screen with QEMU's `screendump`.

To test something new, add a command to `selftest.sh`: a line passes when
its exit status is 0, so `COMMAND | grep TEXT` checks what it printed.

[docs/testing.md](docs/testing.md) describes the other tests, which GitHub
Actions runs too:

| Command | What it does |
| --- | --- |
| `make TESTCPUS=1 selftest` | The self-test on one CPU, where other races show |
| `make IOMMU=1 selftest` | The self-test with an IOMMU, where devices reach only what drivers give them |
| `make KVM=1 test` | The tests on your computer's own CPU (Linux with `/dev/kvm`), with its TSC-deadline timer |
| `make unit` | Unit tests of pure code on your computer, with sanitizers; a few seconds, no QEMU |
| `make analyze` | `clang --analyze` on the kernel and the programs |
| `make UBSAN=1 selftest` | The self-test on a kernel that reports undefined behaviour |
| `make stress` | Everything at once for a minute, then a check that no memory is missing |
| `make secureboottest` | With UEFI Secure Boot on, the signed image boots and changed ones do not |
| `make usbtest` | USB devices that are plugged in and pulled out, and hubs |
| `make faultytest` | USB devices and disks that lie to the kernel |
| `make storagetest` | Disks under load, crashes, and damaged disks |
| `make fstest` | ext4, NTFS, exFAT and encrypted disks, against Linux's own tools |
| `make gltest` | The graphics card with 3D: it draws what the CPU would draw, the text console, sleep, a killed desktop and a panic ([docs/graphics.md](docs/graphics.md)) |
| `make usbboottest` | That `usb.img`, the image for a USB stick, starts as a PC would start it ([docs/real-pc.md](docs/real-pc.md)) |
| `make disktest` | That inos changes nothing on other systems' disks |
| `make panictest` | Every way the kernel can panic, and what it says then |
| `make crashtest` | The ext2 journal after a power cut at many moments |
| `make upgradecrashtest` | Apps after a power cut in the middle of their upgrade |
| `make bench BASE=../other` | Benchmarks, next to another checkout |
| `make check-docs` | Does the system call reference match the kernel? |

## Performance

- `bench` measures memory copies and reading every program in `/bin` three
  times (the first time with an empty cache). `bench check` checks that
  `memset`, `memcpy` and `memmove` give the right bytes.
- `cache` shows the disk block cache: 4 KiB blocks, up to 4 MiB, least
  recently used first out. Reading in order reads up to 16 blocks ahead in
  one transfer, without waiting for it. Writes are write-back: they wait in the cache and a flusher
  thread puts them on the disk within 2 seconds (`sync` at once;
  `shutdown` and `reboot` sync first). `cache writeback off` makes every
  write go to the disk at once. `cache drop` empties it, `cache off` and
  `cache on` switch it. `run diskbench DIR [MiB]` times writing and reading
  a big file (4 MiB on FAT32 under QEMU: writes 0.2 to 16 MB/s, reads 0.8
  to 11 MB/s cold and 54 MB/s cached, from this cache and the FAT cluster
  position each open file remembers).
- Disk transfers use bus master DMA: the IDE controller copies the sectors
  into memory itself and raises IRQ 14 when it is done, so the waiting
  thread sleeps and its CPU is free. A test read at boot checks it works;
  otherwise the driver uses PIO. `dma` shows which, `dma off` and `dma on`
  switch it.
- Programs enter the kernel with the `syscall` instruction, which skips
  the IDT and the interrupt frame that `int 0x80` costs (that still works
  too). `run sysbench` times both.
- `prof start`, `prof stop` and `prof` profile the kernel: while it runs,
  every CPU's timer samples 1000 times a second where that CPU is, and
  `prof` lists the busiest kernel functions (named from the kernel's own
  symbol table, which Limine hands over), the busiest programs, and idle
  time. To profile one command: `prof start; bench disk; prof stop; prof`.
  `addr ADDRESS` names the function at a kernel address, for crash reports
  that have no names ([docs/panics.md](docs/panics.md)).
- `kmalloc` serves sizes up to 1 KiB from slab caches: one free list per
  power-of-two size, and in front of it a small stack of free objects on
  each CPU, used without a lock. Sizes up to 4 KiB get a whole page of
  their own, and bigger ones come from `vmalloc`: pages mapped one by one
  in a region of their own, with a guard page after each (`mem` counts
  them). `slabs` lists the caches; `bench alloc` times both ways. A slab page whose
  objects are all free goes back to the page allocator (one empty page per
  size is kept); `slabs flush` empties the per-CPU stacks first.
- `heap` finds misuse of that memory. Double and invalid frees and damaged
  free lists are always caught; `make run HEAPDEBUG=1` adds canaries, poisoned
  freed memory, `heap top` (who holds memory) and `heap leaks`
  ([docs/testing.md](docs/testing.md)).
- The scheduler has priorities: `nice VALUE ID|NAME` (-10 runs first, 10
  last; `spin 10` starts at 10, and programs can call `nice()`). A thread
  that is passed over ages one step each time, so even nice 10 gets a turn.
  Mutexes have priority inheritance (`inversion` shows what that saves).
- `sched` shows what each CPU does (also `/proc/sched`): how busy it is, its
  threads by state, context switches, and how long threads waited for it.
  `sched reserve MS PERIOD ID|NAME` promises a thread CPU time, `sched idle`
  lets it run only when nobody else wants to, and `cpulimit PERCENT ID|NAME`
  caps a program.
- CPU time is measured exactly, with the TSC at every thread switch: `ps`
  shows it in ms, `top [SECONDS]` shows which threads used the CPUs, and
  `killall NAME` stops programs by name.
- The page allocator is a buddy allocator: free memory sits in blocks of
  1 to 1024 pages with a free list per size, split when taken and merged
  with their buddy when given back, so nothing is ever searched for. A
  bitmap marks reserved memory. It has three ways in: `pmm_alloc_page()`
  for one page, through a 64-page cache on each CPU; `pmm_alloc_pages(order)`
  for 2^order contiguous pages from the buddy lists; and
  `pmm_alloc_contiguous(count, alignment)` for any number of contiguous
  pages at any power-of-two alignment (for DMA and drivers; it carves the
  run out of the free blocks and gives back the rest). `pmm` lists the free
  blocks; `bench pages` times it (in "churn", the case the old bitmap search
  was worst at, it is about 150 times faster).
- 2 MiB pages: the kernel's direct map uses them wherever it can, and
  programs get them for anonymous memory marked with `MAP_HUGETLB` or
  `MADV_HUGEPAGE` (`hugepages never|madvise|always` sets the policy).
  They are split when `fork`, `mprotect` or `munmap` need 4 KiB pages.
- Swap: `swapon /swapfile 16` swaps to a 16 MiB file when free memory runs
  low, and `swapon` shows how much went out and came back. `mem` shows it
  too. A program that wants more memory than there is (even with swap) is
  killed with `SIGKILL`; `ulimit -v KiB` limits programs' address space.
- Shared memory: `shm_open` objects and `MAP_SHARED` file mappings share
  their pages between every process that maps them; `shm` lists them.
- Programs load page by page: starting one reads only its ELF headers, and
  each page comes from the file the first time the program touches it.
  `loader eager` reads every page at start instead, to compare; `run
  spawnbench` times both.
- Programs' memory is mapped on demand: the heap (`memory()`, up to
  256 MiB), the stack (up to 1 MiB) and `mmap` regions cost nothing until
  touched. `run mmaptest` shows a page fault's cost against mapping up
  front, and `run libctest bench` times `malloc`/`free`.
- Tickless idle: an idle CPU stops its local APIC timer instead of waking
  100 times a second for nothing. `cpus` shows each CPU's timer interrupts
  and whether its timer is stopped. The timer is one-shot (TSC-deadline
  where the CPU has it): it fires for the next time-slice tick or the next
  sleeping thread's wake-up time, so sleeps end on time instead of at the
  next 10 ms tick.
- Idle CPUs wait with `mwait` where the CPU has it (`idle hlt|mwait`
  switches), and `cpus` shows how much of the time each spent halted (C1).
- CPU affinity: `taskset CPUS ID|NAME` pins a thread (`sched_setaffinity`
  in programs). Idle CPUs steal waiting threads, and every quarter second
  a balancer evens out busy CPUs (`balance on|off`).
- System calls run with interrupts on, so the timer, IPIs and devices are
  not held off by a long one (`syscalls irqs off` brings back the old way,
  to compare).
- `locks` shows how often each named spinlock and mutex was taken, how
  often someone had to wait, and for how long (`locks reset` starts over).
- A lockup watchdog: every CPU's timer proves it still gets interrupts; one
  that has had them off for a second is sent an NMI, which reports where it
  is stuck (`watchdog test` shows it).
- `time run PROGRAM` shows a program's real, user and system time
  (children included), `pstree` the programs by parent, and `ps` each one's
  parent and process group. A program whose parent ends is adopted by the
  kernel (`getppid` gives 0).
- Pipes hold 64 KiB and copy in two `memcpy`s (`run pipebench`: about
  80-115 MB/s under QEMU, up from 27-54); `poll` waits on pipes, sockets
  and the keyboard.
- `clock_gettime` reads a time page mapped into every program, with no
  system call (`run sysbench`).

## Layout

| Path | What |
| --- | --- |
| `kernel/` | The kernel, a directory for each part ([docs/architecture.md](docs/architecture.md#where-the-kernels-files-are)) |
| `modules/` | Kernel modules; each `modules/NAME.c` becomes `/lib/modules/NAME.ko`, signed ([docs/modules.md](docs/modules.md)) |
| `keys/` | Your private keys, made by `make` the first time. Not in git |
| `user/` | User programs and their library ([docs/architecture.md](docs/architecture.md#where-the-programs-files-are)) |
| `user/commands/` | Programs for the shell; each `NAME.c`, or folder `NAME/`, becomes `/bin/NAME` |
| `user/desktop/` | The desktop and its panels, Terminal and Settings, in the same way ([docs/desktop.md](docs/desktop.md)) |
| `user/services/` | `init`, the session manager, the log and the web server, in the same way ([docs/session.md](docs/session.md)) |
| `user/lib/` | What programs are linked with: `libc`, `system` and `ui` ([docs/userland.md](docs/userland.md)) |
| `user/tests/` | Tests, benchmarks and the toolkit's example; `/bin/NAME` on the test disk only ([docs/testing.md](docs/testing.md)) |
| `user/apps/` | Apps; each `user/apps/NAME/` becomes `/apps/NAME` ([docs/apps.md](docs/apps.md)) |
| `user/ld/` | `/lib/ld-inos.so`, the dynamic linker ([docs/shared-libraries.md](docs/shared-libraries.md)) |
| `user/lua/` | Modules for Lua; each `user/lua/NAME.c` becomes `/lib/lua/NAME.so` |
| `user/tls/` | Safe connections for `https`, on top of Mbed TLS ([docs/tls.md](docs/tls.md)) |
| `user/packages/` | Apps that come as signed packages to install, in `/packages` |
| `root/` | Files copied onto the ext2 disk (`root.img`, disk 0); `root/tests/` only onto the one with the tests (`testroot.img`) |
| `disk/` | Files copied onto the FAT32 disk (`disk.img`, disk 1) |
| `tools/make_keys.sh`, `tools/sign_module.py`, `tools/make_secure_iso.sh` | Make the keys, sign the modules, and build `secure.iso` |
| `tools/make_pictures.py` | Makes the BMP pictures in `root/pictures` |
| `tools/make_disk.py` | Makes the partitioned test disks for `make test` |
| `tools/make_wallpaper.py`, `tools/make_icons.py` | Make the desktop's wallpaper and icons, when `root.img` is built |
| `tools/make_wav.py` | Makes the test tones put in `/sounds` on the root disk |
| `tools/bdf_to_c.py` | Turns the downloaded BDF font into `kernel/drivers/console/font8x16.h` and `kernel/drivers/console/font8x16_more.h` (run by `get-deps.sh`) |
| `docs/` | [How it fits together](docs/architecture.md), the system call ABI, the storage stack, the network, drivers and hardware, power, and the desktop |
| `tests/` | The self-test's boot menu and the script that runs it, the sound check, the host-driven hardware and storage tests, the unit tests (`tests/unit/`), the static analysis and the benchmarks ([docs/testing.md](docs/testing.md)) |
| `Makefile`, `mk/` | How all of it is built ([docs/building.md](docs/building.md)) |
| `limine.conf`, `linker.ld` | Boot menu and kernel link script |

## Credits

- [Limine](https://github.com/Limine-Bootloader/Limine) bootloader and
  [boot protocol](https://github.com/Limine-Bootloader/limine-protocol), downloaded by `get-deps.sh`.
- [Spleen](https://github.com/fcambus/spleen) 8x16 by Frederic Cambus (BSD 2-clause), downloaded and turned into `kernel/drivers/console/font8x16.h` by `get-deps.sh`.
- [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 4.1 (Apache 2.0, or GPL 2.0 or later), and
  Mozilla's list of web authorities from [certifi](https://github.com/certifi/python-certifi) (MPL 2.0), downloaded by `get-deps.sh`.
- [DejaVu Sans](https://dejavu-fonts.github.io/) 2.37 by the DejaVu authors, based on Bitstream Vera (free licence, in `/fonts/LICENSE` on the root disk), downloaded by `get-deps.sh`.
- The pictures in `root/pictures` are drawn by `tools/make_pictures.py`, the wallpaper and the icons by `tools/make_wallpaper.py` and `tools/make_icons.py`.
