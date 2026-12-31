# Userland: the shell, the C library and the programs

This is how programs on inos get floating point, a full C library, a
POSIX-style shell and the usual tools, and how Lua runs on top of all of
it. The review items it covers are 1, 11 and 66 to 70.

## Floating point in programs (item 66)

The kernel is built with `-mno-sse`, so the x87, SSE and AVX registers belong to
user programs only. `kernel/arch/x86_64/cpu/fpu.c` keeps them per thread:

- Every CPU sets `CR4.OSFXSR` and `CR4.OSXMMEXCPT`, clears `CR0.EM` and
  sets `CR0.MP` and `CR0.NE` (`fpu_init_cpu`, from `main` and `ap_main`).
- A thread starts with `CR0.TS` set. Its first floating-point instruction
  traps (#NM, vector 7); `fpu_trap` loads a clean state (x87 reset, MXCSR
  0x1F80) and marks the thread `fpu_used`. A thread that never computes in
  floating point never pays anything.
- `schedule()` calls `fpu_switch` before `switch_context`: the old thread's
  state is saved into `struct thread` if it used the FPU, and the next
  thread's is loaded, or `CR0.TS` is set again.
- If the CPU has AVX, `CR4.OSXSAVE` and `XCR0` turn it on, and the state is
  saved and loaded with `XSAVE` and `XRSTOR`: 832 bytes, 64-byte aligned
  (x87 and SSE, a header, the upper halves of ymm0-ymm15). The first CPU
  decides for them all. Without AVX it is `FXSAVE` and `FXRSTOR`, 512
  bytes, and an AVX instruction is `SIGILL`.
- `fork` copies the caller's live state into the child; `execve` drops it;
  a new pthread starts without one.
- A signal handler starts with a clean state. The interrupted state is
  saved in the signal frame and comes back with `sigreturn` (reserved bits
  in MXCSR and in XSAVE's header are cleared first, so a program cannot make
  the load fault in the kernel). If the thread had no state, the handler's is
  dropped on return.
- Vectors 16 (x87 error) and 19 (SIMD error) are `SIGFPE`, as divide by
  zero (vector 0) already was. QEMU's emulator (TCG) never raises vector
  19, so the self-test accepts the flag being set there instead.
- AVX-512 is not enabled in `XCR0`, so it is `SIGILL`, never silently
  corrupted state. Its registers would make the signal frame larger than
  the smallest signal stack (`MINSIGSTKSZ`, 2048 bytes).

Programs are built for any x86-64 CPU, so the compiler does not use AVX by
itself. A program that wants it marks a function with
`__attribute__((target("avx2")))`, and calls it only after checking that the
CPU has it (`cpuid`) and the kernel turned it on (`OSXSAVE`, then `xgetbv`),
as `kernel_has_avx` in `user/tests/fputest.c` does.

`USER_CFLAGS` no longer has `-mno-sse`, and `-nostdlibinc` keeps the host's
`/usr/include` out of program builds. `fputest` checks threads computing at
once, a handler that clobbers xmm registers and the rounding mode, fork,
execve and both kinds of `SIGFPE`; the same for ymm registers, and a signal
frame the handler spoiled. `make AVX=0` with any QEMU target leaves AVX out
of the CPU, to test the other way.

## The C library (items 66, 67)

The library in `user/lib/libc` now has the standard headers a C program
expects, each one usable on its own: `stdio.h`, `stdlib.h`, `string.h`,
`ctype.h`, `math.h`, `setjmp.h`, `locale.h`, `assert.h`, `time.h`,
`fnmatch.h`, next to the POSIX ones it had. `libc.h` still brings in all
of it.

| Part | Files | Notes |
| --- | --- | --- |
| Buffered files | `stdio.c`, `stdio_impl.h` | `FILE` with one buffer used for reading or writing at a time; `fopen`/`fdopen`/`freopen`, `fread`/`fwrite`, `fgets`, `getline`, `ungetc`, `fseek`/`ftell`, `setvbuf`, `tmpfile`, `popen`/`pclose`, `flockfile`. Each stream has a recursive lock, so threads may share one. |
| Formatted output | `printf.c` | `%f %e %g %a` (and upper case) next to the integer formats, flags `- 0 + space #`, sizes `hh h l ll z j t L`, `%n`, `asprintf`. |
| Formatted input | `scanf.c` | `sscanf`, `fscanf`, `scanf`: `%d %i %u %x %o %c %s %[...] %n %f %e %g %p`. |
| Numbers | `strtod.c`, `stdlib.c` | `strtod` (decimal and hex, `inf`, `nan`), `strtoll`, `atof`, `bsearch`, `realpath`, `mkstemp`, `system`, `atexit`. |
| Maths | `math.c` | `sqrt`, rounding, `fmod`, `frexp`/`ldexp`, `exp`, `log`, `pow`, trigonometry, hyperbolic functions, and float versions. |
| Jumps | `setjmp.c` | `setjmp`/`longjmp`, `sigsetjmp`/`siglongjmp`. |
| Time | `time.c` | `gmtime`, `mktime`, `strftime` (all of C99's conversions), `clock`. inos keeps UTC, so local time is UTC. |
| The rest | `locale.c`, `getopt.c`, `string.c` | the "C" locale, `assert`, `getopt`, `fnmatch`, `strtok`, `strcasecmp`, `strpbrk`, `strsignal` and more. |

Decisions worth knowing:

- **stdout and stderr start unbuffered**, as inos's `printf` always was:
  each `printf` is still one `write`, so output from forked children and
  from `write()` never comes out twice or out of order. A program asks for
  buffering with `setvbuf`, as the tools do; `exit` flushes every stream
  (`_exit` does not), and `fork` flushes them first so nothing is printed
  twice. Reading `stdin` flushes a buffered `stdout` first, so a prompt
  shows.
- **`printf` is exact.** A double is an integer times a power of two, so
  its decimal digits are found with big-number arithmetic and rounded once
  (to nearest, ties to even): `printf("%.20f", 0.1)` gives
  `0.10000000000000000555`, as glibc does.
- **`strtod` is correctly rounded.** A guess from x87 long double
  arithmetic is checked against the exact value with big integers and
  moved one step at a time to the nearer neighbour. `stdiotest` round-trips
  3000 random doubles through `%.17g` and back, bit for bit.
- **The maths functions use the x87.** Logarithms, powers and trigonometry
  run on 80-bit long doubles with `fyl2x`, `f2xm1`, `fsin`, `fpatan` and the
  like, so the double results are within about an ulp (usually exact).
  `fma` is not fused.

`stdiotest` checks all of this; `libctest` still checks the older half.

## Tools as programs (item 68)

Each is `user/commands/NAME.c`, so `/bin/NAME`, and takes its options with `getopt`:

| Program | Options |
| --- | --- |
| `cat` | `-n`; `-` is standard input |
| `ls` | `-l` (type, permissions, links, size, time, link target), `-a`, `-d`, `-1` |
| `grep` | `-i -v -n -c -l -q -F -E`; patterns with `. [] [^] [[:class:]] ^ $ * + ?` and top-level `\|` |
| `wc` | `-l -w -c` |
| `head`, `tail` | `-n N` (`tail` keeps a ring of lines, so pipes work) |
| `cp`, `mv`, `rm` | `cp -r`, `rm -r -f`; `mv` copies across file systems |
| `mkdir`, `rmdir`, `touch` | `mkdir -p` |
| `sort`, `uniq` | `sort -r -n -u`, `uniq -c -d` |
| `tee`, `seq`, `sleep`, `echo`, `true`, `false`, `basename`, `dirname`, `kill` | `tee -a`, `sleep 0.25`, `kill -l`, `kill -TERM ID` |

Accounts and permissions (item 71) added `login`, `su`, `passwd`,
`adduser`, `deluser`, `id`, `whoami`, `chmod` and `chown`: see
[security.md](security.md).

The kernel shell keeps its own built-in commands of the same names; these
are the ones `/bin/sh` and other programs use.

## The shell, `/bin/sh` (items 1, 11, 69)

`user/commands/sh.c` reads a complete command (asking for more lines if it is not
finished), parses it into a tree, and runs the tree. Words stay as written
until they run; then they are expanded (parameters, `$(...)`, `$((...))`),
split at `IFS`, matched against files, and their quotes removed.

- **Pipelines run at once.** Each command of `a | b | c` is its own
  process, joined by kernel pipes, and the shell waits for all of them.
  `seq 1 1000000000 | head -n 3` ends at once: `head` exits and `seq`
  gets `SIGPIPE`. `$?` is the last command's status; `!` inverts it.
- Lists: `;`, `&` (with `$!` and `wait`), `&&`, `||`, newlines.
- Redirections: `<`, `>`, `>>`, `<>`, `2>`, `2>&1`, `>&-`, and
  here-documents `<<END` (expanded) and `<<'END'` (not), with `<<-` for
  tabs. A compound command can be redirected: `while read x; do ...; done < file`.
- Compound commands: `if`/`elif`/`else`, `while`, `until`, `for` (over words,
  or over `"$@"`), `case` with `|` patterns, `{ ...; }`, `( ... )`, and
  functions `name() { ...; }` with their own `$1`... and `return`.
- Parameters: `$?`, `$$`, `$!`, `$#`, `$0`-`$9`, `$@`, `$*`, `${VAR}`,
  `${VAR:-x}`, `${VAR:=x}`, `${VAR:+x}`, `${VAR:?msg}`, `${#VAR}`,
  `${VAR#p}`, `${VAR##p}`, `${VAR%p}`, `${VAR%%p}`; `VAR=x command` for one
  command only; `export` for the environment.
- Builtins: `cd` (`cd -` too), `pwd`, `exit`, `export`, `unset`, `set`
  (`-e`, `-x`, `--`), `shift`, `echo`, `test` and `[`, `true`, `false`, `:`,
  `read` (`-r`, `-p`), `wait`, `eval`, `.` and `source`, `exec`, `return`,
  `break N`, `continue N`, `type`, `umask`.
- `sh` alone reads commands (with `$PS1` and `$PS2` prompts on a
  terminal, where Ctrl+C stops the running command but not the shell). In a
  terminal window it edits lines too: arrows, history, Ctrl+R and Tab
  (`lineedit.c`); on the text console the kernel does the editing;
  `sh FILE ARGS` runs a script; `sh -c 'TEXT' NAME ARGS` runs text. A text
  file without `#!` that is run by name is run as a script.
- **Job control**, in a terminal window: each pipeline is a process group of
  its own, and `tcsetpgrp` says which one the terminal belongs to. Ctrl+Z stops
  it and gives the shell back, `jobs` lists what is stopped or runs in the
  background, `fg %1` and `bg %1` let it go on, `kill %1` and `wait %1` take a
  job too, and the shell says when a background job is done. A program in the
  background that reads the terminal is stopped (`SIGTTIN`) until `fg`. All the
  threads of a stopped program stand still. The text console has no job
  control: it is not a pseudo-terminal (`kernel/ipc/pty.c`).
- Not there yet: aliases, arrays, `printf`
  as a builtin, `trap`, `getopts`, tilde forms other than `~` and `~/`.

The kernel shell (`kernel/shell/shell.c`) has real pipes too, for its built-in
commands as well as for programs (`run PROGRAM ...`), in any mix. All the
commands of `a | b | c` run at once, joined by kernel pipes (`run_stages`):

- A command that reads input (`READS_INPUT` in its table: `cat`, `grep`,
  `head`, `tail`, `wc`, `less`, `run`, `time` ...) gets a kernel thread of its
  own. It reads with `shell_input_line` or `shell_input_piece`, which wait for
  the pipe, and may keep nothing in static data.
- The others run one after another on the shell's thread, so `cd` and
  `export` still change the shell. They read nothing, so their end of the pipe
  is closed first: `run seq 1 1000000000 | echo done` ends at once.
- Built-in commands print through `kprintf`. A `print_capture` (`print.h`)
  catches that and, at the end of each line, hands it to the pipe, waiting
  while the pipe is full. A command never waits like that with a mutex: what
  it prints then stays in memory until it lets go.
- When nobody reads a command's output any more, a program gets `SIGPIPE`,
  and a built-in command stops at its next `shell_stopped()`.
- `run` gives a program the pipes themselves (`syscall_give_pipe`).
- Ctrl+C reaches every command of the pipeline (`shell_interrupted`).

The output of `> file` is still written when the command ends. The
kernel passes a program's arguments as one string split at spaces, so
quotes do not survive `run sh -c '...'`: put such commands in a script
and use `run sh FILE`.

## Lua (item 70)

Lua 5.4.7 builds as `/bin/lua`, unchanged, as a test of the C library.
`make` (or `get-deps.sh`) fetches its source from Lua's GitHub mirror into
`third_party/lua` (not kept in this repository; MIT licence) and compiles
`onelua.c` with `-DLUA_USE_POSIX`, so `io.popen`, `os.tmpname`,
`os.execute` and friends use the library's `popen`, `mkstemp` and
`system`. `/tests/luatest.lua` checks numbers (`printf`, `strtod`), the
maths library, patterns, coroutines, errors (`setjmp`/`longjmp`), files,
`io.popen` through `/bin/sh`, environment variables and time.

It uses the C library as a shared one, so that `require` can load modules written
in C from `/lib/lua`. `require "sys"` gives `sleep`, `now`, `pid` and `uname`
([shared-libraries.md](shared-libraries.md#a-module-for-lua)).

Building it found two library bugs that a simpler program would not have:
`read_line` in `stdio.h` clashed with Lua's own function of that name (it
is inos's own, so it moved to `inos.h`), and Lua calls `ungetc` while it
holds a stream's lock, which needs the lock to be recursive.

## Trying it in QEMU

```
make run TESTS=1
run sh                          # the shell; try the lines below, then exit
ls /bin | sort -r | head -n 3
seq 1 1000000000 | head -n 3    # ends at once: the pipe is real
for f in /tests/*; do wc -l $f; done
x=0; while [ $x -lt 5 ]; do x=$((x + 1)); done; echo $x
exit
run seq 100 | run grep 5 | run wc -l     # the kernel shell's pipe of programs
run seq 1 1000000000 | grep 99 | head -n 3   # and of built-in commands
ping 127.0.0.1 100 | cat -n     # a line each second; Ctrl+C ends both
cat | run upper                 # each line comes back at once; Ctrl+D ends
run lua                         # Lua's prompt; print(math.pi, 2^0.5) then Ctrl+D
run lua /tests/luatest.lua
run sh /tests/shtest.sh
run stdiotest
run fputest
```

`make test` runs `fputest`, `stdiotest`, `shtest.sh` and `luatest.lua`,
and the endless-pipe line, as part of the self-test.
