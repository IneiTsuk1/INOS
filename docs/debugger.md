# The debugger

`/bin/debug` stops a program where you say, shows who called whom and what is in its
memory, and runs it line by line. It works in a terminal window, in the text console and
from a script. Under it is one system call, `ptrace`, which any program may use.

## A first look

```
debug /bin/cat /etc/motd        a new program: it waits before its first instruction
(debug) break main
(debug) continue
breakpoint 1, main at user/commands/cat.c:32
(debug) next
(debug) bt
(debug) print $rdi
(debug) quit
```

```
debug -p 42                     one that runs already; quit lets it go on
debug -c "break write; continue; bt; quit" /bin/echo hello
```

`-c` takes the commands from its argument, with `;` between them, and ends after the last.
An empty line repeats `step`, `next`, `stepi`, `nexti` or `continue`. Ctrl+C stops the program,
not the debugger. A name may be cut short as long as it is clear. `help` lists all commands,
and `man debug` explains each.

A crash is a good reason to use it: run the program in `debug` and `continue`. It stops at
the instruction that failed, and `bt` shows how it got there.

## What it knows

Programs are built with line tables (`-gline-tables-only`, DWARF 4) and frame pointers, and
their names stay in the file. So the debugger can turn an address into a function, a file and
a line, and the other way. It does not know types or local variables: those would make the
programs several times bigger. `print NAME` shows a global variable by its size, `x` shows
bytes, and `$rdi`, `$rsi`, `$rdx`, `$rcx`, `$r8` and `$r9` hold a function's arguments at its
start.

| File | |
| --- | --- |
| `user/commands/debug/symbols.c` | Reads the ELF symbol table and the DWARF line table |
| `user/commands/debug/target.c` | Starts, attaches to and asks the program: everything that calls `ptrace` |
| `user/commands/debug/steps.c` | `next`, `step`, `finish`, and the walk along the frame pointers |
| `user/commands/debug/main.c` | The commands |

## ptrace

The declarations are in `include/inos/abi.h`, the function in `sys/ptrace.h`. The requests that
Linux has too keep its numbers; those from 32 on are inos's own.

| | |
| --- | --- |
| Begin | `TRACEME` in a child before `execve`, or `ATTACH` |
| Wait | `waitpid`: `WIFSTOPPED`, and then `EVENT` says why it stopped |
| Look | `GETREGS`, `READ`, `MAP`, `THREADS` |
| Change | `SETREGS`, `WRITE`, `BREAK`, `UNBREAK` |
| Go on | `CONT`, `SINGLESTEP`, `DETACH`; `INTERRUPT` stops it again |

**All threads stop together.** Whatever happens to one of them, the others stop too, and only
then does `waitpid` come back. So what the debugger reads cannot change as it reads.
`SINGLESTEP` runs one thread for one instruction while the others stay where they are.

**The kernel keeps the breakpoints.** The debugger says where, and never sees the `int3` byte:
`READ` gives the program's own code. On `CONT` the kernel runs the instruction below a
breakpoint once and puts the breakpoint back. A child made by `fork` gets none, and none is
left when the debugger lets go or dies.

**A signal is shown before it arrives.** The debugger chooses what the program gets, with the
last argument of `CONT`. A signal that the program ignores is not shown. A stop signal is shown
but not passed on, because the program has stopped already.

**When the debugger ends,** a program that it started ends too, and one that it attached to goes
on.

### Who may

A debugger can make a program do anything. So it must have every right of that program
already (`may_watch` in `kernel/syscall/sys_trace.c`):

- the same user and group, real and effective, or root with all of its capabilities;
- no right given up with `deny` that the program still has, and no capability missing;
- an app may only watch programs of the same app. Apps with limits cannot get out that way.

A set-user-id program that starts under a debugger does not change its user. One that runs
already belongs to another user and gives `EPERM`. `/bin/init` and what the kernel's own shell
started cannot be watched, because `waitpid` could not tell about them.

### Limits

- No floating point registers, and no watchpoints (stop when a variable changes).
- A thread inside a system call keeps its registers: `SETREGS` gives `EBUSY`.
- 128 breakpoints in one program.
- One debugger for one program. A child made by `fork` is not watched.
- No memory dumps of programs that crashed (core files).

## In the kernel

`kernel/syscall/sys_trace.c` is the call: rights, breakpoints and access to memory. `kernel/process/trace.c` is what
the watched program does itself: it reports an event, stops, and goes on. An `int3` or a single
step in a program reaches it through `kernel/arch/x86_64/interrupts/idt.c`, a signal through `kernel/process/signal.c`, and a new
program through `kernel/process/user.c`. A thread that stops is on its way back to its own code, so it
holds no lock.

`WRITE` works on code too, as breakpoints do. The page is copied for this program first, so
that no other program that runs the same file sees the change.

## Tests

`run debugtest` checks each request, who may use them, threads, signals, `fork` and `execve`
under a debugger, and `/bin/debug` itself through `-c`. `fuzz` makes random requests to a
program that runs, and `calltest` gives each request bad addresses.
