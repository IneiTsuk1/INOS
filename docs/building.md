# Building inos

`./get-deps.sh` once, then `make run`. The [README](../README.md#build-and-run) lists the tools
to install. This page is about the build itself: what can be made, where its rules
are, and how it knows what to make again.

## What can be made

| Command | What it makes |
| --- | --- |
| `make` | `myos.iso`: the kernel with its boot loader |
| `make run` | That and the disks (`root.img`, `disk.img`), started in QEMU |
| `make run-hw` | The same with a USB keyboard, mouse and stick, and a sound card |
| `make debug` | The same as `run`, and QEMU prints every interrupt and stays open after a triple fault |
| `make usb.img`, `make usb.zip` | A stick for a real PC ([real-pc.md](real-pc.md)) |
| `make secure.iso` | An image for Secure Boot ([secure-boot.md](secure-boot.md)) |
| `make syscall-docs`, `make abi` | Files in git that are made from the source, after a new system call ([abi.md](abi.md)) |
| `make testdisks` | The self-test's disks, to start QEMU with by hand |
| `make clean` | Removes what was built, but not `disk.img`, `root.img` and `testroot.img` |

[testing.md](testing.md) lists the tests.

What inos wrote on `disk.img` stays until a file in `disk/` changes. `root.img` is made afresh whenever
a program or a file of `root/` does, and what was written on it is gone: keep your own files on
`disk.img` (`/fat` in inos).

## Options

They go on the command line, such as `make VGA=std run`.

| Option | With | What it does |
| --- | --- | --- |
| `DEMO_BUGS=1` | the kernel | Two unsafe system calls for the `exploit` demo ([security.md](security.md)) |
| `UBSAN=1` | the kernel | Reports undefined behaviour while it runs. Compiles every kernel file again, and once more when you leave it out |
| `KEYS=DIR` | the kernel, modules, packages | Another folder than `keys/` for the private keys ([modules.md](modules.md)) |
| `HEAPDEBUG=1` | `run`, `selftest`, `stress` ... | Watches every kernel allocation. The kernel is the same, only its command line differs |
| `TESTS=1` | `run` | The disk with the test programs, `testroot.img` |
| `VGA=std`, `GL=1`, `FULL=1`, `RES=1920x1080` | `run` | Another graphics card or size of the screen ([graphics.md](graphics.md)) |
| `IOMMU=1`, `AVX=0` | all that starts QEMU | A machine with an IOMMU, or a CPU without AVX |
| `KVM=1`, `TESTCPUS=N`, `TESTDIR=DIR` | the tests | The PC's own CPU, how many CPUs, and where the disks and logs go ([testing.md](testing.md)) |
| `STRESS_SECONDS=60` | `stress` | How long |
| `BENCH_RUNS=5`, `BASE=DIR` | `bench` | How many runs, and the checkout to compare with |
| `MKE2FS=/sbin/mke2fs` | the disks | Where `mke2fs` is, if it is not on your `PATH`. `debugfs`, `e2fsck` and `tune2fs` are taken from there too |
| `USB_ROOT_SIZE=256M` | `usb.img` | How big the stick's file system is |

The build notices another `DEMO_BUGS` or `UBSAN`, so there is no need for `make clean`. It is needed for
other `KEYS`: the kernel and its modules follow, but signed packages only if the key's file is newer.
`usb.img` keeps its size until something in it changes. The other options change no file that is built.

## Where the rules are

The `Makefile` has the tools and `clean`, and reads these in order. Each uses the
variables of those before it.

| File | What is in it |
| --- | --- |
| `mk/downloads.mk` | What is not in git: where it comes from, its version and its checksum |
| `mk/kernel.mk` | The kernel, its keys and its modules |
| `mk/programs.mk` | The library, the programs, apps, packages and shared libraries |
| `mk/images.mk` | The images that a machine starts from, and the disks |
| `mk/machine.mk` | QEMU's machine, `run`, `run-hw` and `debug` |
| `mk/tests.mk` | The tests in QEMU |
| `mk/checks.mk` | The unit tests, the static analysis and the checks of the docs |

What is built goes in `build/` (the kernel's objects in `build/obj/`, modules in `build/modules/`,
the unit tests in `build/unit/`) and `user/build/`, with the same folders as the source.

## New files

A new `.c`, `.asm` or `.h` in a folder of the kernel or of the library is found by itself. So is
a program, a module, an app, or a file in `root/` or `disk/`
([architecture.md](architecture.md#adding-things)). These need a line:

| To add | Where |
| --- | --- |
| A file of the kernel or the library to the unit tests | `UNIT_KERNEL` or `UNIT_LIBC` in `mk/checks.mk` |
| A program that uses the shared library | `DYNAMIC_PROGRAMS` in `mk/programs.mk` |
| Something to download | A rule in `mk/downloads.mk`, with a checksum, and a line in `get-deps.sh`. A header also goes in `DOWNLOADED_HEADERS` |

## What is made again

- **Headers.** The compiler writes a `.d` file next to each object, with the headers that it read
  (`DEPFLAGS`). `make` reads those the next time, so a changed header compiles the files that
  include it, and no others. No rule lists headers.
- **Headers that are downloaded or made** (`limine.h`, the fonts, `module_key.h`, `module_abi.h`)
  must be there before the first compile, when there is no `.d` file yet. They stand behind a `|` in
  the rules: "make this first, but do not compile again because it is newer". Whoever includes one is
  compiled again through its `.d` file.
- **Flags.** An object depends on the `Makefile` and on the file in `mk/` with its rule, so new flags compile
  it again. For `DEMO_BUGS` and `UBSAN` there are `build/*.flag`, which are only written when the setting
  is another one.
- **Modules** work with one build of the kernel only. `module_abi.h` has a number made of all the kernel's
  headers and flags, so a change of any kernel header builds every module again.

`make -n` says more than it would do: it takes the `.flag` files and `module_abi.h` for changed, because it
does not run the commands that compare them.
