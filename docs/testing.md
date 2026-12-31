# Testing inos

Most tests run inside inos, under QEMU. The machine's own shell runs a script,
and the kernel ends QEMU with the verdict. GitHub Actions
(`.github/workflows/selftest.yml`) runs everything below on each push and pull
request.

| Command | Time | Finds |
| --- | --- | --- |
| `make test` | 6 min | What does not work: the self-test, then the hardware tests |
| `make TESTCPUS=1 AVX=0 selftest` | 3 min | Code that needs a second CPU to go on, or a CPU with AVX |
| `make IOMMU=1 selftest` | 3 min | A driver whose device reaches for memory it was not given |
| `make KVM=1 test` | 10 min | What only a real CPU does; needs Linux with `/dev/kvm` |
| `make unit` | 10 s | Wrong results, bad memory accesses and undefined behaviour in pure code |
| `make analyze` | 3 min | Paths that use NULL, uninitialised or freed memory |
| `make UBSAN=1 selftest` | 4 min | Undefined behaviour while the kernel runs |
| `make HEAPDEBUG=1 selftest` | 4 min | Misuse of kernel memory: overruns, use after free, double frees |
| `make stress` | 1.5 min | Races, and memory that is not given back |
| `make storagetest` | 1.5 min | Files that change under load, after a crash or on a damaged disk |
| `make fstest` | 1 min | Files of other systems that are read wrong, exFAT disks that others would find broken, encrypted disks that `cryptsetup` does not open, and damaged disks that crash a driver |
| `make gltest` | 1 min | A graphics card with 3D that draws something else than the CPU, does not give the screen back, or takes QEMU down |
| `make usbboottest` | 2 min | A USB stick that does not start: BIOS, 64-bit and 32-bit UEFI, no serial port, an older USB controller |
| `make disktest` | 2 min | A byte that inos changes on another system's disk without being asked |
| `make secureboottest` | 15 s | A link in the Secure Boot chain that lets something through ([secure-boot.md](secure-boot.md)) |
| `make usbtest` | 2 min | What goes wrong when USB devices are plugged in and pulled out, and behind hubs |
| `make faultytest` | 5 min | What a device can do to the kernel by saying what is not true |
| `make panictest` | 0.5 min | Whether the kernel's last report is right, for every way it can break ([panics.md](panics.md)) |
| `make crashtest` | 1 min | What the ext2 journal does not save when the power goes |
| `make upgradecrashtest` | 30 s | Apps that are half upgraded when the power goes ([packages.md](packages.md#tests)) |
| `make bench BASE=DIR` | 3 min | What got slower |
| `make check-docs` | 1 s | System calls that the docs do not have, or have wrong |

Everything goes in `build/`, on copies of the disks. `TESTCPUS=N` sets the
number of CPUs (4), `AVX=0` leaves AVX out of them, and `TESTDIR=DIR` another
place than `build/`, so that two runs can go on at once. `IOMMU=1` adds an IOMMU, for any
target that starts QEMU, and `IOMMU=aw-bits=48,caching-mode=on` one of another kind.

`KVM=1` runs inos on the computer's own CPU instead of QEMU's emulated one.
They differ: the emulated one has no TSC-deadline timer, and forgives mistakes
that a real one does not (`sysret` on AMD CPUs, for one). GitHub's machines are
sometimes Intel and sometimes AMD, and the log's `model name` line says which.

## The self-test

[`root/tests/selftest.sh`](../root/tests/selftest.sh) is a list of commands for
the kernel's shell. A line passes when its exit status is 0, so
`COMMAND | grep TEXT` checks what it printed. The log is `build/test.log`:
look for `FAILED`.

Big tests are programs of their own (`user/tests/*test.c`), which print a line per
check and end with 1 if one failed. To run only yours while you work on it, boot
`make run TESTS=1` and type `run NAME`, or put it in a script of its own as
`make stress` does.

**The tests are on a disk of their own.** `root.img` is what people get: no test programs, no
`/tests`. `testroot.img` is the same with `root/tests` as `/tests` and the programs of `user/tests`
(tests, benchmarks, and the example `widgets`) in `/bin`. The tests boot that one, and so does `make run TESTS=1`.
A new `user/tests/NAME.c` is there without another change.
`check.h` beside them prints a line per check and counts, and `clocks.h` has clocks finer than `now_ms`.

The two lines that need a second CPU ask `/tests/onecpu.sh` first.

`tests/hwtest.py` tests from the outside what a script inside cannot: typing,
the mouse, the power button, the picture on the screen.

## Unit tests

`tests/unit/` builds a few of the kernel's and the library's files for the host:
paths, wildcards, numbers and text, partition tables, FAT names, `printf`,
`malloc` and others. They run with the address and undefined-behaviour
sanitizers. `printf` and `strtod` are compared with the host's own.

Both kinds of source define `memcpy` and friends, and so does the host. So each
program's symbols get `inos_` in front (`link_unit` in the `Makefile`), and
`tests/unit/kernel_stubs.c` stands in for what the kernel's files call. A new
test is a `test_*.c` with functions that `unit.h` describes.

Needs clang's runtime: `libclang-rt-18-dev` on Ubuntu 24.04.

## Static analysis

`tests/analyze.sh` runs `clang --analyze` on every C file. Warnings that were
looked at and are false alarms are in `tests/analyze-known.txt`, each with the
reason. A new warning fails: repair the code, or if it is wrong too, add a
line there that says why.

## Docs and the ABI

`make check-docs` needs no machine. It compares the system calls with
[syscalls.md](syscalls.md), looks for code that reaches a program's memory in its own way, and
fails if a number or structure that programs know has changed ([abi.md](abi.md)).

## Undefined behaviour in the kernel

`make UBSAN=1` builds the kernel with `-fsanitize=undefined`, and `kernel/debug/ubsan.c`
prints what the checks find: overflow, bad shifts, misaligned pointers, array
bounds. Each place is reported once, on the serial port. The self-test fails if there
was one. The next `make` without it builds the ordinary kernel again.

## Misuse of the kernel heap

`HEAPDEBUG=1` with `run`, `debug`, `selftest` or `stress` boots the same kernel
with `heapdebug` on its command line. (Or add the word to `cmdline:` in
`limine.conf`.) `kernel/mm/heap/heapdebug.c` then watches every `kmalloc`:

| Mistake | How it is found |
| --- | --- |
| Overrun, underrun | Random canary bytes around each allocation, checked by `kfree` and `heap check`. Above 992 bytes the pages next to it are unmapped, so going further faults at once |
| Use after free | Freed memory is filled with `0x6B` and kept back for the next 512 frees (256 KiB at most); a write to it is found when it leaves, or by `heap check`. Above 992 bytes it is unmapped, so any use faults |
| Double free, free of something else | Each allocation has a record; the report says who allocated and who freed it |
| Memory taken for zeros | New memory is filled with `0xA5` |
| Leak | `heap mark`, do the work, `heap leaks`: what is still there, by the function that allocated it |

A report looks like this, and any makes the self-test fail:

```
[HEAP] WARNING: Double free
[HEAP] Address: 0xffff8b2c8e41be10
[HEAP] Allocated: 48 bytes
[HEAP] Allocated by: free_twice()+0x23
[HEAP] Freed by: free_twice()+0x37
[HEAP] Found by: free_twice()+0x3f
[HEAP] Thread: 0 (main)
```

After a page fault in the kernel, `heapdebug_describe(address)` says whose memory
that was. The mode makes `kmalloc` about 25 times slower, which most work
hardly shows.

Without it, `kfree` still refuses a double free and a pointer that is not from
`kmalloc`, and damaged free lists are noticed (`slab.c`). It does not look at
whole pages (1 KiB to 4 KiB): there only the page allocator's own check helps.
`heap test` makes each mistake on purpose.

## Stress

`stress [SECONDS [SEED [KIND]]]` is a program: twelve others start programs, use
pipes, signals, `mmap`, threads and files at the same time. Then everything has to
be gone and the free memory as before. Longer runs find rarer faults:
`make stress STRESS_SECONDS=600`. When it fails, `KIND` (0 to 5) runs one kind of
work alone.

`ipcstress` and `winstress` do the same for IPC and for windows, and
`fuzz` makes random system calls. All are in the self-test, for a few seconds each.
`calltest` passes hostile arguments, one kind at a time ([syscall-audit.md](syscall-audit.md)).

## USB

`tests/usbtest.py` has QEMU plug devices in and pull them out while inos runs
(QMP's `device_add` and `device_del`): sticks that programs are writing to, keyboards
with a key held, hubs with all that is behind them. `ONLY="stick hubs"` runs only
those parts (stick, input, hubs, desktop).

`tests/faultytest.py` plays devices that lie. For USB it answers QEMU's `usb-redir`
itself: 20 devices made by hand (descriptors with no length, sectors of 3 bytes, a hub
with 255 ports) and 25 random ones. For disks it is the other end of `vhost-user-blk`,
and finishes requests that nobody made. After each lie inos must still work, and at the
end no memory may be missing. Then it cuts devices off while programs use them.
`ONLY="usb disk cut names"` chooses parts, and `SEED=N`
makes the same random devices again.

## Storage

`tests/storagetest.py` boots the machine several times on the same disks:

1. **Load:** every disk driver and file system is busy at once. After a clean
   shutdown `e2fsck` and `fsck.fat` must find nothing to repair.
2. **Crash:** QEMU is killed in the middle of many small changes, four times. inos
   must notice and mount the disks, what was synced must be whole, and
   `e2fsck` must be able to repair the rest.
3. **Damage:** `debugfs` breaks a disk that is switched off. inos must put wrong
   free counts right, and must not write to a disk whose root is no directory.

`tests/crash.py` (`make crashtest`) goes further for the journal: it notes every
write to a disk, builds what the disk would hold after a power cut at many
moments, and checks each with `e2fsck` and with inos ([storage.md](storage.md)).

`tests/fstest.py` (`make fstest`) runs the kernel's drivers for ext4, NTFS and exFAT, and
`cryptdisk`'s part of encrypted disks, as programs on this computer (`tests/fs/`), with sanitizers. It makes
disks with Linux's tools, fills them through Linux, and compares every name, size
and byte. Then it damages them at random. It mounts disk images, so it needs root's rights (it uses `sudo`), and
`ntfs-3g exfatprogs exfat-fuse cryptsetup-bin`.

`tests/disktest.py` (`make disktest`) boots inos beside a disk with FAT32, ext4, ext3 and NTFS.
`ONLY="beside alone asked crypt window"` chooses parts: all files read right and not a byte of the disk
changed; no root disk marked; `mount -w` and `root=`; encrypted disks; and the Disks app.
Needs `ntfs-3g exfatprogs cryptsetup-bin`.

`SEED=N` chooses the moments of `storagetest.py`'s crashes, and of `usbtest.py`'s pulls, again.

## Benchmarks

`tests/bench.sh` runs the benchmarks that inos has, and `tests/benchmark.py`
makes a table of them. With `BASE`, the folder of another checkout that is built
already, both versions run in turns on the same computer, five times
each, and the best runs are compared:

```bash
git worktree add ../inos-main origin/main
(cd ../inos-main && ./get-deps.sh && make test.iso root.img disk.img)
make bench BASE=../inos-main
```

In GitHub Actions the table is on the run's summary page, compared with `main`.
QEMU without KVM on a shared computer is noisy: the same code differs by a factor of
two between runs. So a number is marked only if every run was slower than each
of the other version's and the best by more than 30%, and it is a warning, never
a failure.
