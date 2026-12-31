# The system log

One log for the whole machine: the kernel, services and apps say in it what happens, and everybody reads it
in the same way. A record has a number, a time, a level, who said it, what it is about, and one line of text.

```
 kernel: kprintf, klog ----\
 services, desktop programs  > the log, in the kernel's memory --> logd --> /var/log
   (what they print) -------/        |
 any program: log_info() --/         +--> logs, Log Viewer, System Monitor
```

## From a program

```c
#include "log.h"

log_info("Listening on port %d", port);
log_warning("%s: %s: using the defaults", path, strerror(errno));
log_about("disk", LOG_ERROR, 0, "%s is full", name);
```

| Level | For |
| --- | --- |
| `log_debug` | Only of use to who looks for a mistake. `logs` and the Log Viewer hide it at first |
| `log_info` | Something happened, as it should |
| `log_warning` | It goes on, but somebody may want to know |
| `log_error` | Something did not work |

- One message is one line of at most 400 bytes; the rest is cut off. Control characters become spaces, so nobody
  can forge a second line.
- `log_about` adds a topic (a word of up to 15 characters) and flags. `LOG_PRIVATE` is for what other users must not
  read. Never log a password, also not with that.
- The kernel adds the time, the process, the user and the program's name. A program cannot pretend to be another.
- None of these waits for the disk, needs a permission, or changes `errno`.
- More than 500 messages in 10 seconds from one process are left out. The next one says how many.

**A program that only prints needs no change.** What a service or a program of the desktop writes to standard output is
logged as information, and to standard error as a warning. A program run in a shell or a terminal prints for the person there, and
that is not logged.

From a script or a shell: `logs write [-l LEVEL] [-t TOPIC] MESSAGE`.

## From the kernel

`kprintf` and `kprintf_error` are enough. Each line becomes a record, as information or an error. `xhci: 2 ports` and
`[disk] a read failed` say what it is about: the word goes in the topic. What the kernel's shell answers to a command is
not logged, except lines with a `[topic]`.

`klog(level, topic, format, ...)` in `log.h` says the level, too. It may be called from an interrupt, not from an NMI, and
is there for modules. `LOG_DEBUG` is logged and not shown on the console.

```c
klog(LOG_WARNING, "power", "%d %% left", percent);
```

- `[user] ...` lines, about a program that crashed, count as that program's own, so its user sees them.
- A line with one of the kernel's addresses in it is private. It would tell a program where the kernel is, which KASLR hides.

`log.c` keeps the records in two rings in static memory: 96 KiB for the kernel, 160 KiB for programs. So it works from the
first message of the boot, needs no heap, and a program that writes for ever pushes out only what programs said.
`klog.c` is something else: the bare text of the console for the report of a panic ([panics.md](panics.md)).

## Who sees what

| Who | Sees |
| --- | --- |
| Everyone | What the kernel and services (users below 1000, and `nobody`) said, unless it is private |
| A user | Also all that their own programs said |
| root (`CAP_FILES` or `CAP_READ_FILES`) | Everything |
| An app without `files-read` | The system's messages, and its own |

The kernel decides that in `sys_log.c`, for each record. The files follow the same rule.

## Reading

| | |
| --- | --- |
| **Log Viewer** | A window with search, level, source, and "Earlier too" for what was kept from before this start. It follows what is new ([apps.md](apps.md#log-viewer)) |
| **System Monitor** | Its page Messages has the newest 100 warnings and errors. "What it said", with the right button on a program, opens the Log Viewer with only that program |
| `logs` | The same in a shell: `logs -l warning`, `logs -p httpd -f`, `logs -a disk` (`man logs`) |
| `log_next` | For a program: gives one record after another. `log_kept` reads the files |

Below them are two system calls, `log_write` and `log_read` ([syscalls.md](syscalls.md)). `log_read` never
waits, so a program that follows the log looks again now and then. Its structures begin with their size and may grow
([abi.md](abi.md)).

## What is kept

The service `log` (`user/services/logd.c`) looks once a second for what is new and writes it to `/var/log`:

| File | Has | Who may read it |
| --- | --- | --- |
| `system.log` | The system's messages | everyone |
| `user-1000.log` | What the programs of user 1000 said | that user |
| `private.log` | The system's private messages | root |

```
2026-12-28 15:17:14.123 warning httpd 12 65534 - the text
```

That is date, time (UTC), level, program, process, user, topic or `-`, and the text. A file over 256 KiB becomes `FILE.old`, in the
place of the one before, so each kind takes about 512 KiB at most. If the service crashes, it goes on where it was.
When the machine starts, the service says if the machine was not shut down properly the last time.

## What it does not do yet

- The last second before a power cut or a panic is not on the disk. A panic shows its messages on the screen.
- There is no limit on how many users have a file, and the times to keep and sizes are not settings.
- Records are text. There are no fields besides those above.
- Nothing is sent to another machine.

## Tests

- `make unit`: topics, levels, private addresses, cutting, the limit, both rings, and the lines of the files.
- `run logtest` (self-test): what the calls refuse, forging, who sees what, and the files.
- `run fuzz` and `run calltest` make both calls with random and bad arguments.
- `tests/hwtest.py`, `test_logs`: the Log Viewer and System Monitor in the desktop, and a crash in the log.
