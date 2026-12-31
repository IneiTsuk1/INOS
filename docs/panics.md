# When the kernel breaks

What happens when the kernel finds a bug in itself, how to read what it says,
and what to call when you write kernel code.

## A panic

`panic(format, ...)` (`kernel/core/panic.h`) stops the whole machine, and so does an
exception in the kernel that has no better answer. The other CPUs stop, and this
goes to the serial port and the screen, whoever has the screen:

```
================================================================
                       INOS KERNEL PANIC
================================================================
Reason:  Page fault: the kernel wrote to 0x0000000000000008, which is not mapped
CPU:     2 of 4
Thread:  0 (main)
Process: none, it is the kernel's own thread

RIP ffffffffe0925ce5  RSP ffff94268f9d26c0  RFLAGS 00000246
RAX 0000000000000000  RBX ffffffffe0b1673a  ...
CR0 000000008001003b  CR2 0000000000000008  ...

Backtrace (the kernel is 1581944 KiB above its link address):
  0xffffffffe0925ce5  panic_test+0x115
  0xffffffffe08f5a72  cmd_panic+0x12
  ...
Other CPUs:
  CPU 0: stopped, thread 11 (desktop)
  0xffffffffe0937892  call_cpus+0x192
  ...
The last messages before it:
  ...
System halted.
```

- **CPUs** are counted from 0. "did not stop" means that a CPU did not take the
  NMI: it was in an NMI handler, or its hardware is stuck.
- **A source line** from an address: take the KiB above the link address (times
  1024) off it, and give the rest to `llvm-addr2line -e build/kernel -f`.
- **With `selftest`** on the command line a panic ends QEMU at once, as a failure.

### What it can rely on

What broke may be anything, so the report uses very little:

| It does without | Because |
| --- | --- |
| Locks | The CPU that holds one has been stopped |
| `kprintf` | It locks, follows the thread's captures and may allocate. `print_format` does only the formatting |
| The heap | Its buffers, its stack (16 KiB) and the last messages (`klog.c`) are static |
| The stack it came from | It may be full |
| GS, and so `cpu_current` and stack canaries | The local APIC's ID says which CPU this is. A broken GS is said, and repaired |
| Pointers it finds | `vmm_readable` looks in the page tables first |

If a part of the report faults all the same, that part ends, the report says so
and goes on with the next one. After 16 faults it just halts. When several CPUs
panic at once, the first one reports, and the others' reasons are in its list.

It still needs working page tables for the kernel itself, and its own code and
data to be whole. It is not written to a disk.

## Bugs that end one thread

Some bugs leave the rest of the kernel usable: touching a program's memory
directly (SMEP, SMAP), running off a kernel stack, writing over a canary. If the
thread holds no mutex, only that thread ends, with a stack trace in the log. If it
holds one, others would wait for it for ever, so that is a panic.

The lockup watchdog (`watchdog`) prints a stack trace of the stuck CPU too.

## Stack traces

`backtrace.h` walks the saved frame pointers: the kernel and its modules are built
with `-fno-omit-frame-pointer`. Interrupts and system calls break that chain, so
the walk knows the entry stubs' return addresses (`common_stub.return` and so on)
and goes on with the registers saved there. A stub that is new needs a line there.
`ksyms.c` names the functions. For a module it knows only the module and how far
into its code the address is.

Missing from a trace: a function whose last act was a call that the compiler made
a jump, and the caller of one that was interrupted in its first two instructions.

What programs and the kernel say while all is well is in the [system log](logging.md).

## Which one to use

| Something is wrong | Do this |
| --- | --- |
| A program asked for something impossible | Return `-errno` |
| Memory or a device is not there | Return an error; the caller decides |
| The kernel's own data is wrong, and there is a safe way to go on | Say so once, with `backtrace_here` and `backtrace_print(&b, kprintf_error)`, and go on |
| There is nothing to go on with | `panic("what is wrong, with the numbers")` |

Never print a message and halt: the other CPUs would go on, and the screen
may belong to the desktop.

## Trying it

`panic KIND` in the kernel's shell breaks the kernel in one of these ways
(`kernel/debug/panic_test.c`): `call`, `read`, `write`, `jump` (to NULL), `stack`, `smash`,
`printing` (with the print lock held), `gs`, `all` (the other CPUs at once), `stuck` (another
CPU has interrupts off), `report` (the report itself faults). `make panictest` runs
each in a machine of its own and checks the report.
