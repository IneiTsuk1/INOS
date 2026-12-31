# How inos fits together

inos is a monolithic kernel (`kernel/`), a C library and programs that run on it
(`user/`), and the files that go on its disk (`root/`). This page says which
part does what, how the parts meet, and the rules that code in them must keep.
Each part has a page of its own with the details:

| Page | About |
| --- | --- |
| [syscalls.md](syscalls.md), [syscall-table.md](syscall-table.md) | What programs can ask of the kernel; the same by number |
| [abi.md](abi.md), [syscall-audit.md](syscall-audit.md) | What of that may change, and how; what the kernel checks on the way in |
| [storage.md](storage.md) | Disks, partitions, the block cache, file systems |
| [network.md](network.md) | From the card to the sockets |
| [app-api.md](app-api.md) | What an app can ask of the system: sound, notifications, files, devices, settings, power, system information |
| [hardware.md](hardware.md) | Timers, power, serial port, USB, sound |
| [graphics.md](graphics.md) | The graphics card: who has the screen, and what a driver must do |
| [drivers.md](drivers.md) | What drivers have in common: matching, starting, stopping, what a device was given |
| [memory.md](memory.md) | What each page may be and whom it belongs to, kernel stacks |
| [security.md](security.md) | Users, permissions, capabilities, address randomisation, canaries |
| [modules.md](modules.md), [secure-boot.md](secure-boot.md) | Signed kernel modules; a boot where each step checks the next |
| [session.md](session.md) | init, services, logging in, shutting down |
| [gui.md](gui.md), [desktop.md](desktop.md), [gui-api.md](gui-api.md) | The desktop, and programs with windows |
| [apps.md](apps.md) | Application packages |
| [userland.md](userland.md) | The C library, the shell, the tools |
| [shared-libraries.md](shared-libraries.md) | `dlopen`, the dynamic linker, modules for Lua |
| [debugger.md](debugger.md) | `/bin/debug` and `ptrace` |
| [logging.md](logging.md) | The system log: how programs and the kernel say what happens, and who reads it |
| [panics.md](panics.md) | What happens when the kernel breaks, and which call to use when |
| [building.md](building.md) | What can be built, with which options, and how the Makefile works |
| [testing.md](testing.md) | How all of it is tested |

## The layers

```
 programs     apps (/apps)   tools (/bin)   sh   init, session   desktop
                    \             |          |        |          /
 library             user/lib: POSIX headers, windows, widgets, pthreads
 ------------------------------ syscall / sysret ---------------------------------
 calls        syscall_entry.asm -> syscall.c (table) -> sys_*.c, one for each subsystem
                    |                  |                    |                |
 objects      process, signal     vfs, pipe, pty       channel, unixsock   socket
              futex, mmap, shm    poll, eventfd        display             tcp, udp
                    |                  |                                     |
 services     thread, vmm, swap   ext2, ext4, fat, exfat, ntfs            ip, ipv6
              heap, pmm, tlb      tmpfs, procfs, devfs                       |
                    |             bcache, crypt, blockdev                 net, packet
                    |                  |                                     |
 drivers      lapic, ioapic,      ata, ahci, nvme,     xhci, hda,         e1000e,
              timer, refclock     virtio_blk           keyboard, mouse    loopback
```

A layer calls the one below it. The other way it goes through function
pointers that the upper layer gives (`struct blockdev_ops`, the file systems'
operations, `netdev.h`, `usb.h`'s class drivers), so a new disk driver or file system is a
new file and one line where the others are registered.

The kernel's shell (`shell.c` and `cmd_*.c`) stands beside this: it is the
machine's root console, and calls the kernel's functions directly.

## Where the kernel's files are

| Directory in `kernel/` | What is in it |
| --- | --- |
| `core` | `kmain`, printing, the log, panics, the command line, switching off and sleep |
| `arch/x86_64` | What is about this processor: `cpu`, `interrupts`, `paging`, `smp`, and `platform` (ACPI, timers, the clock chip) |
| `mm` | Memory: `physical` pages, `virtual` areas and swap, the `heap` |
| `process` | Threads and the scheduler, locks, programs, signals |
| `ipc` | What programs talk to each other with: pipes, channels, Unix sockets, shared memory, futexes, terminals |
| `syscall` | The table of system calls and a `sys_*.c` for each subsystem |
| `security` | Permissions, capabilities, app manifests, canaries, random numbers; `crypto` |
| `block` | Every disk as a `struct blockdev`: the cache, partitions, encryption. No hardware |
| `fs` | `vfs`, with the mounts at boot, and the file systems. `ext2` has ext4 and the journal, `fat` has exFAT, `devfs` has `/proc` and tmpfs |
| `drivers` | A directory for each kind of device; `core` has what all drivers share, `pci` and `iommu` what is between them and the machine |
| `net` | From frames to sockets. The cards are in `drivers/network` |
| `module` | Loading signed modules, and what they may use |
| `shell` | The kernel's shell and its commands |
| `debug` | Stack traces, symbols, the profiler, UBSan |
| `lib` | Strings, paths, wildcards |

The Makefile finds a new file, and a new directory, by itself. A header is included by
its name alone (`#include "vfs.h"`), so two headers may not have the same name. Objects
are in `build/obj/`, with the same directories.

Some functions have no caller yet, and are kept for later: `ata_model`,
`ata_sector_count`, `ata_read` and `ata_write` (`ata.c`), `gfx_part` and `gfx_blit`
(`gfx.c`), `balance_on`, `journal_commits`, `kstack_bounds`, `neighbour_forget_all`,
`process_wait`, `ramdisk_there`, `vfree` and `vmm_split_user_range`. No test runs them
either, so try one out before you rely on it.

## The interfaces between the parts

Each part has a header, or a few, that the rest of the kernel uses. The header says what every
function does; this table is about what is easy to get wrong. The rest of a part's headers are
its own: those named `*_internal.h`, and what only its files include.

| Part | Its door | To know before you call |
| --- | --- | --- |
| Messages | `print.h`: `kprintf`; `log.h`: `klog` | From an interrupt too, but not from an NMI. `panic` (`panic.h`) is for what cannot be gone on from ([panics.md](panics.md)) |
| Physical pages | `pmm.h`: `pmm_alloc_page_for(owner)`, `pmm_alloc_contiguous` | The answer is a physical address, 0 if there is no memory. Say whose the page is: that decides who may map it ([memory.md](memory.md)) |
| Heap | `heap.h`: `kmalloc`, `kfree` | NULL if there is no memory, and the caller has to go on. Not for what a device reads or writes: that is `dma_alloc` |
| Page tables | `vmm.h`: `vmm_map`, `vmm_map_user` ... | They ask `mapping.h` whether the page may be mapped so, and refuse if not. After taking a mapping away, `tlb_shootdown` (`tlb.h`), and only then free the page |
| A program's memory | `usercopy.h`: `copy_from_user`, `copy_to_user`, `copy_in` | The only way to it. Check the copy, never the original again: another thread may have changed it |
| Threads | `thread.h`: `thread_create`, `wait_queue_sleep`, `thread_unblock` | `thread_create` gives an id, not a pointer: the thread may be gone already. A wait ends early when a signal comes: give the caller -EINTR. Locks: [below](#which-lock-and-when) |
| Files | `vfs.h`: the `vfs_*` functions for callers, `struct vfs_ops` for a file system | A file system leaves out what it cannot do (NULL). `vfs.c` checks the directories on the way to a file; whether the file itself may be read or changed, the system call asks (`perm.h`) |
| Disks | `blockdev.h`: `blockdev_read`, `blockdev_write`; `blockdev_add` and `struct blockdev_ops` for a driver | Sectors are 512 bytes here, whatever the disk has. Through the block cache (`bcache.h`). `submit` may not sleep; `finished` is called with interrupts off. Retries and errors are dealt with here, not in the driver |
| Drivers | `driver.h`: `struct driver` with `probe`, `remove`, `lost` | These three may sleep, and are called one at a time. `probe` answers 0 or -errno. What the device was given is taken back for you ([drivers.md](drivers.md)) |
| Memory for devices | `dma.h`: `dma_alloc`, `dma_allow`, `dma_forbid`, `dma_flush` | Protection is by the page. After `dma_forbid` the page is only safe to use again after `dma_flush` |
| Devices that misbehave | `devguard.h`: `guard_strike`, `guard_cut` | From anywhere, interrupts too. Count only what no working device does, not what strangers can send through it |
| Network cards | `netdev.h`: `struct netdev_ops`, `netdev_add` | `send` takes the packet over, also when it fails, and never waits. One card |
| Sockets | `socket.h`: `socket_connect`, `socket_accept` ... | Negative errno. `nonblock`: -EAGAIN instead of waiting; a signal: -EINTR |
| The graphics card | `gpu.h`: `struct gpu_ops`, `gpu_add` | All may sleep but `stop` and `halt`, which give back the firmware's picture at once. `halt` is for a kernel that is ending: no locks ([graphics.md](graphics.md)) |
| USB devices | `usb.h`: `usb_control`, `usb_transfer` | They wait for the device, so not from an interrupt. It can be pulled out at any moment: then every transfer fails, and `usb_gone` says so |
| Sound cards | `sound.h`: `struct sound_driver`, `sound_register` | One thread of `sound.c` calls the driver, nobody else |
| Between programs | `channel.h`, `poll.h`: `poll_notify` | A channel carries whole messages. What makes a descriptor ready calls `poll_notify`, which never sleeps |
| Rights | `perm.h`: `perm_may`; `caps.h`: `caps_have` | They are about the calling process, so ask in its system call and not in a kernel thread. Ask for the capability, never whether it is root ([security.md](security.md)) |
| Programs | `syscall.h` and `sys_*.c` | [A system call, from end to end](#a-system-call-from-end-to-end) |

## Where the programs' files are

| Directory in `user/` | What is in it |
| --- | --- |
| `commands` | What people type in a shell: `sh`, `ls`, `grep`, `ping`, `mount` ... `app` (packages), `debug` and `cryptdisk` have a folder each |
| `desktop` | The display server (`desktop/`), its panels (`topbar.c`, `dock.c`, `launcher.c`, `icons.c`, `quick.c`, `toast.c`), the login screen, Terminal, Settings (`settings/`) |
| `services` | What runs in the background: `init`, `session`, `logd`, `httpd` |
| `apps` | A folder for each app in `/apps`, with its manifest. Terminal's and Settings' have only that: the programs are in `/bin` ([apps.md](apps.md)) |
| `packages` | Apps that come as packages to install |
| `lib/libc` | C and POSIX, and `inos.h` with the calls that only inos has |
| `lib/system` | The rest that needs no window: accounts, apps, sound, devices, settings, the log, `net.h` ... |
| `lib/ui` | Windows, the toolkit, drawing, fonts, pictures |
| `tls`, `ld`, `lua` | Safe connections, the dynamic linker, modules for Lua |
| `tests` | Tests and benchmarks, on the test disk only |

In `commands`, `desktop` and `services`, `NAME.c` becomes `/bin/NAME`. One too big for a
file is a folder `NAME` with a `main.c`. The Makefile finds both by itself. Headers of the
library are included by their name alone, so two may not have the same one.

Each part of the library builds on those before it: `libc` uses neither of the others, and
`system` no window. The exceptions are `settings.c` and `power.c`: they tell the desktop
what changed through `window.c`.

## From power-on to the desktop

1. Limine loads `build/kernel` at a random address, sets up the screen, and
   jumps to `kmain` (`main.c`) on one CPU, in 64-bit mode. It hands over the
   memory map, the framebuffer and the other CPUs through `limine.h`.
2. `kmain` sets up, in this order: the serial port and the screen; GDT, IDT
   and the CPU's protection bits; the page allocator, our own page tables, the
   heap; interrupts and timers; threads. From there it is thread 0.
3. `smp_init` starts the other CPUs. Each takes our page tables and its own
   stack in `smp.asm`, and then runs threads as the first one does.
4. PCI, the network, sound, disks and USB. `storage_mount_boot` mounts the
   root file system at `/` and the rest. If no disk has one, that is the copy that
   Limine loaded, if there is one (`ramdisk.c`). Then `usb_watch` starts to look for
   USB devices that come and go.
5. `/bin/init` starts what `/etc/services` lists, above all the session manager, which
   shows the login screen ([session.md](session.md)). Thread 0 ends up in the
   kernel's shell on the serial port.

With `selftest` on its command line the kernel runs a script in that shell
instead, and ends QEMU with the verdict.

## Memory

| Addresses | What |
| --- | --- |
| `0x400000` and up | A program: code, data, then from `0x10000000` its heap; `mmap` regions above |
| just below `0x7FFFFFFFF000` | The program's stack, moved down by a random amount |
| `0x7FFFFFFFF000` | The time page, the same for every program, read-only |
| from Limine's HHDM base | The direct map: all of RAM (random with KASLR) |
| `0xFFFFC00000000000` | The kernel heap's blocks |
| `0xFFFFC80000000000` | `vmalloc`: big allocations, a guard page after each |
| `0xFFFFE00000000000` | Kernel stacks, 16 KiB each (main's 64 KiB), a guard page below each |
| `0xFFFFFFFF80000000` and up | The kernel itself, moved by a random amount |

- **Pages** come from `pmm.c`: a buddy allocator with a small cache on each CPU.
  Code that needs one page calls `pmm_alloc_page_for` and says what for; only
  DMA needs more in a row.
- **What a page may be** (read, written, run) is one table, `mapping.c`, that
  the functions in `vmm.c` keep to: [memory.md](memory.md). A new part of the
  kernel's address space needs a line there.
- **Kernel memory** comes from `kmalloc`: slab caches up to 1 KiB, a page up to
  4 KiB, `vmalloc` above. `heapdebug` on the kernel's command line watches
  every allocation ([testing.md](testing.md)). The first-fit heap is only used with
  `slabs off`.
- **Programs' memory** is a list of areas (`vm_area`, `mmap.c`). Nothing is
  mapped until it is touched: the page fault handler finds the area and fills
  the page with zeros, from a file, from swap, or with a copy of a page that
  `fork` shared.
- **Every mapping that goes away** needs `tlb_shootdown` before its page is
  used again: other CPUs may still have it in their TLBs.
- **User pointers** are only followed by `copy_from_user`, `copy_to_user` and
  their relatives. They check the range and survive a bad page. SMAP makes the CPU
  refuse anything else.

## Threads and CPUs

- The code is in `kernel/process`: `thread.c` makes and ends threads,
  `scheduler.c` picks who runs, `sleep.c` has everything that waits, `idle.c` what
  a CPU does with nothing to run, `sched_attr.c` nice values, classes and limits,
  `thread_signal.c` signals and kills. They share `thread_internal.h`, which has
  the rules for their locks; the rest of the kernel uses `thread.h`.
- `struct thread` is both a kernel thread and a program's thread. A program's
  first thread holds what belongs to the process (memory, files, signals);
  its other threads point to it with `owner`. `thread_process(t)` gives it.
- Each CPU has its own run queue and timer. The most urgent thread runs first
  (below). Idle CPUs take threads from others, and a balancer evens out the
  rest.
- An interrupt can end a time slice anywhere in the kernel, except with
  interrupts off, so also inside a system call.
- A thread cannot free its own stack. It becomes `THREAD_DEAD`, and
  `thread_reap` frees it later: from the idle threads, and from whoever makes
  a new thread when several wait, because a busy CPU is never idle.
- A kill does not take a thread away in the middle of kernel work. It is noted
  (`kill_pending`), sleepers in an interruptible wait are woken, and the
  thread ends itself on its way out, holding nothing. Only one that is in user
  mode and waits for its turn, or that just sleeps, ends on the spot.
- When the machine sleeps, programs stop at the same place, on their way back to
  user mode, where they hold nothing ([power.md](power.md)).

### Who runs first

`thread_rank` gives each thread one number, and the lowest runs:

| Class | Its rank | Set with |
| --- | --- | --- |
| Reserved (`SCHED_DEADLINE`) | Far below 0, by deadline: the earliest first | `sched reserve MS PERIOD ID`, `sched_setattr` |
| Normal | The nice value, less one each time it was passed over (aging) | `nice` |
| Idle (`SCHED_IDLE`) | Above all others: only when nobody else wants the CPU | `sched idle ID` |

- A thread that becomes ready takes the CPU at once if its rank is lower than
  the one the running thread was picked with (`poke_cpu`). Among equals the
  time slice is 50 ms.
- **A reservation** promises `runtime` in every `period` (`reserve.c`). One CPU
  keeps it, and the thread stays on that CPU. No CPU promises more than 80%,
  so the others always get the rest. When the budget is used up, the
  thread is a normal one until the period is over. This is not hard
  real-time: interrupts, and kernel code that holds a spinlock, still come first.
- **An idle thread inside a system call** counts as nice 10, because it may
  hold what others wait for.
- **Priority inheritance** (`mutex.c`): who waits for a mutex lends its rank to
  the holder, and along the chain if that one waits too. The loan ends when the
  holder has no mutex left. An rwmutex remembers four of its readers for this.
  `inversion` measures what it does: without it a thread at nice -10 loses
  about a second to threads that do not even have the mutex. Mutexes inside
  programs (`pthread_mutex_t`) do not have it yet.
- **CPU limits** (`cpu_limit`, `cpulimit`): a program over its limit sleeps on
  its way back to user mode, where it holds nothing (`thread_check_limits`).
  Debts are paid back at the limit's rate, so the average is right although
  time is counted at ticks.

### Seeing what the scheduler does

`sched` or `/proc/sched` shows for each CPU how busy it is, its threads by
state, its context switches, and how long ready threads waited for it.
`/proc/stat` has the same for programs, a `cpuN NAME VALUE` line for each
fact; times are in microseconds since the start, but `busy_percent` and
`recent_worst_wait_us` are about the last second. `/proc/PID/status` has a
thread's class, limit, switches, loans and waits. A CPU runs one thread at a
time, so `running` is 1 or 0.

## Which lock, and when

| Lock | Use it for | May its holder sleep? |
| --- | --- | --- |
| `struct lock` (`lock.h`) | Short work on data that several CPUs share. Interrupts are off while it is held | No |
| `struct mutex`, `struct rwmutex` (`mutex.h`) | Work that waits for a disk or for memory | Yes; never in an interrupt handler |
| Atomics | One number or flag | - |

The order, where two are held:

- a mutex before a spinlock, never the other way round (its holder may not sleep);
- `process_lock` before `threads_lock`;
- the VFS's mount table before one mount;
- a mutex's `guard`, then `lending_lock`, then a run queue's lock (`mutex.c`);
- two run queues: `lock_pair` takes the lower CPU's first.

**Going to sleep without missing the wake-up.** A thread first says that it
waits (it puts itself in the queue, and sets `interruptible`), and only then
looks once more at what it waits for and at `thread_interrupted()`. The other
side first changes that, and then looks for who waits. Both have a full
fence between the two steps. With either order turned round, each can miss
the other, and the thread sleeps for ever. `thread_block_interruptible` and
`wait_queue_sleep` do it right: use them instead of a loop of your own.

## A system call, from end to end

`read(fd, buffer, 100)` in a program:

1. `user/lib` puts `SYS_READ` in `rax` and the arguments in registers, and runs
   `syscall`.
2. `syscall_entry.asm` switches to the thread's kernel stack and saves the
   registers as a `struct interrupt_frame`.
3. `syscall_dispatch` turns interrupts on, and calls `table[0]`, `sys_read`.
4. That borrows the open file, so that another thread's `close` cannot take it
   away, and reads from the file system, pipe, socket or terminal behind it.
   A file goes through `vfs_read`, its file system and the block cache.
5. The result goes in `rax`: a count, or `-errno`. On the way out come a kill
   that arrived meanwhile, then a signal's handler, then `sysret`.
6. The library turns `-errno` into -1 and `errno`.

## What the CPU can do

`cpu_features.h` has one list of CPU features. `cpu_has` says what the CPU offers
(from CPUID, found first thing in `kmain`), `cpu_on` what inos has switched on or
uses. Code that needs a feature asks `cpu_on`; only the code that switches it on
looks at `cpu_has`. Another CPU that lacks something in `cpu_on` is left out at
boot. `cpuid` and `/proc/cpuinfo` show the list.

## Adding things

| To add | Do this |
| --- | --- |
| A system call | A number in `include/inos/syscalls.h`, `sys_x` and a `CALL` line in `kernel/syscall/`, a wrapper in `user/lib`, a line in [syscalls.md](syscalls.md), then `make syscall-docs` and `make abi`. Reach the program's memory only through `usercopy.h`, and follow the rules in [abi.md](abi.md). Test it in `posixtest` or `ipctest`; give it a line in `user/tests/fuzz.c` and, if it takes an address, in `user/tests/calltest.c` |
| A command of the kernel's shell | A function and a line in its table in a `cmd_*.c` (with `READS_INPUT` if it reads what is piped into it: see `shell.h`); a page in `root/man/` if one line does not explain it |
| A program | `user/commands/NAME.c`, or `desktop` or `services`; it becomes `/bin/NAME`. One that only tests or measures goes in `user/tests/`, and is on the test disk only ([testing.md](testing.md)) |
| A kernel module | `modules/NAME.c`; it becomes `/lib/modules/NAME.ko`, signed ([modules.md](modules.md)) |
| A disk driver | A file that fills in `struct blockdev` and calls `blockdev_add`, and its line in `storage.c` |
| A file system | A file that fills in `struct vfs_ops` (`vfs.h`), and its line in `storage.c` |
| A CPU feature | A line in `cpu_features.h`, and `cpu_on.x = true` where it is switched on |
| A test | A line in `root/tests/selftest.sh` ([testing.md](testing.md)) |
