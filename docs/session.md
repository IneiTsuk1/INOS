# Booting, logging in and shutting down

After the kernel has found the hardware and mounted the disks, programs run
the machine:

```
 kernel            kernel/core/main.c, kernel/core/init.c: start /bin/init
    |
 /bin/init         starts the services in /etc/services, starts crashed ones again,
    |              ends them all before the machine goes off
 /bin/session      the session manager: has the screen, and lends it
    |
    |-- login:     /bin/desktop as nobody, showing only /bin/greeter's window
    `-- a user:    /bin/desktop as that user, with their startup programs
```

The kernel's own shell is still there, on the serial port and on the text
console. It is the machine's root console. In ordinary use nobody meets it:
starting, logging out, restarting and switching off show pictures, not text.
You get it with recovery mode (below), or when there is no desktop.

## Recovery mode

Press a key in the first two seconds after switching on, and pick
`INOS (recovery mode)`. It boots without the desktop: the kernel's messages
and root's shell have the whole screen. Type `recovery` for the usual repairs
(a new password, a user's settings or startup programs to forget) and
`desktop` to try the desktop again. In this mode root's launcher also has
"Text console", to come back.

This shell asks for no password. Whoever can reach the keyboard at boot is
root, as with the entry it replaces.

The entry puts `recovery` on the kernel's command line (`text`, the old name,
does the same). `/proc/cmdline` shows the line. inos also ends up on the text
console by itself when there is no root file system, or the login screen
crashes three times in a minute. The kernel's log goes to the serial port in
every mode.

## Logging in

The login screen asks for a name and a password (`guest`/`guest` and
`root`/`root` on the disk as built; `passwd` and `adduser` change that). The
desktop and everything started from it then run as that user. "Log out" in the
launcher closes the windows and comes back here.

To skip it, put a user's name in `/etc/autologin`. That user is then logged in
once at each boot, without a password; after "Log out" the login screen shows.
In the kernel's shell: `echo guest > /etc/autologin`.

## Startup programs

`/etc/startup` lists the programs that start with everyone's desktop, one a
line: `PROGRAM ARGUMENTS`. A user with a file `.startup` in their home directory
gets that list instead. As it comes, it opens no window.

## Services

`/etc/services` lists what init runs in the background, one a line:

```
NAME = WHEN [OPTIONS] PROGRAM ARGUMENTS
```

| WHEN | Started |
| --- | --- |
| `boot` | with the machine |
| `desktop` | the same, but not in recovery mode |
| `manual` | when `service start NAME` asks, or a service that needs it starts |

| Option | Meaning |
| --- | --- |
| `needs=A,B` | It runs only while A and B are ready. They start first, also if they are `manual` |
| `after=A,B` | If A and B start too, they go first. It does not start them, and starts without them if they fail |
| `ready=start` | It is ready as soon as it runs. This is so if nothing is said |
| `ready=tell` | It is ready when it calls `service_ready()` (`user/lib/system/service.h`) |
| `ready=end` | A job that is done once, such as a check: ready when it has ended with exit code 0 |
| `within=SECONDS` | It has failed if it is not ready by then. 15 if nothing is said, at most 3600 |

For example, a server that must have its database, and logs if there is a log:

```
log      = boot   ready=tell /bin/logd
database = manual after=log ready=tell /bin/databased
server   = boot   needs=database after=log /bin/serverd
```

Use `needs` only for what a service cannot work without: it is stopped when that
stops or crashes. Everything else is `after`.

To start one with less than root has, put `/bin/caps run` before it ([security.md](security.md#capabilities)).

- **What a service prints** goes into the system log, and the service `log` keeps that on the disk
  ([logging.md](logging.md)): `logs -p httpd`.
- `service` lists them, and `service start|stop|restart NAME` manages one. Only
  root (`CAP_SERVICES`) may do that. `service start httpd` starts the web server.
  `start` comes back when the service is ready, or says why it cannot be.
- **When one that others need stops or crashes**, those stop first (after a crash: at
  once), wait, and start again when it is ready again. `service` shows them as
  `waiting for NAME`.
- **When one that others need cannot start**, they do not start either, and init says
  so. The rest of the machine starts as usual.
- **Mistakes**: services that need each other in a circle, or one that does not exist,
  do not start. An `after` that closes a circle is left out. init says so at the start.
- **`service reload`** reads the file again, without a restart of the machine. A new
  line for a service that runs counts from its next start. If something runs that
  the new list does not have, or without what it needs by the new list, init says so
  and keeps the old list.
- **One that fails or crashes** starts again after a moment. After five times
  within a minute of starting, init gives up on it. One that ends with exit code
  0 is done.
- **In recovery mode** a `boot` service that needs a `desktop` one does not start.
- **Asking init** is for many at once: a program that connects to init and says nothing keeps
  nobody waiting.
- **Stopping one** sends `SIGTERM`, and `SIGKILL` after 8 seconds. Nobody else waits
  for that: init goes on with the other services and requests meanwhile.

`user/lib/system/servicelist.c` reads the lines and works out the order; it starts nothing, so
`make unit` tests it. `user/services/init.c` compares what should run with what does, each time
something changes, and does what can be done at once.

## When something crashes

| What | What happens |
| --- | --- |
| A program started from the desktop | A notification at the top right says which, and why |
| The desktop | It starts again for the same user, with their startup programs, and says so. The windows are lost: programs end when their window does |
| The desktop, 3 times in a minute | Back to the login screen |
| The login screen, 3 times in a minute | The text console |
| The session manager | init starts it again, with the login screen |
| init | Everything it started ends, and the text console shows |

## Restarting and shutting down

"Restart" and "Shut down" are in the launcher and on the login screen, for
everyone at the machine. From a shell, root has `shutdown` and `shutdown -r`. The
kernel shell's `shutdown` and `reboot` and the power button do the same:

1. The desktop asks every window to close, and waits up to 1.5 seconds.
2. init ends the services: each before what it needs or comes after, and the others at the same time.
3. The kernel writes everything to the disks, and switches off or restarts.

If init does not manage that in 20 seconds, the kernel goes on without it.

"Sleep" in the launcher, and `shutdown -s`, end nothing: programs stand still, and go on when somebody wakes
the machine ([power.md](power.md)). The desktop asks for it with a byte in a pipe that the session manager lent it,
and that asks init, which does not count the time as time that a service took.

## How the desktop runs without root's rights

Only root may take the display, and the display server must not be root: it
handles input from every program, and starts programs for the user. So the
session manager takes the display itself, listens on the channel `/display`,
and lends both to `/bin/desktop` as open descriptors. That has more good
effects:

- The text console does not flash between the login screen and the desktop, or
  when a desktop crashes: the session manager still has the screen.
- Nor does it show while the machine goes down. init says so first
  (`reboot(RB_SOON_OFF)` or `RB_SOON_RESTART`), and when the session manager
  then gives the screen back, the kernel leaves "Shutting down..." or
  "Restarting..." on it. If ACPI does not switch the machine off, or the
  kernel panics, the text shows after all.

Every program waits for the desktop's answers, so the session manager starts it
at nice -5: it goes before the programs, which may keep the CPUs busy. Only root
may set that, so it does it before it becomes the user. What the desktop
starts has the normal priority again.
- No other program can take the name `/display` and pretend to be the desktop.
- Programs that connect while a desktop restarts just wait a moment.

The login screen's display server runs as `nobody`, and accepts windows from
root only. A program that somebody left running cannot put a fake password
window there. Only the greeter, which reads `/etc/shadow`, is root.

"Text console" is in root's menu only, and only in recovery mode, because that console is a root shell.
The session manager checks it too, and does not rely on the menu.

## Not there yet

- A program without a window that a user left running goes on after they log
  out, as on most Unix systems.
- One desktop at a time: no switching between users who are both logged in, and
  no lock screen: whoever wakes the machine from sleep has the desktop as it was.

## Tests

The self-test starts and stops services, and the desktop as root. `run servicetest` adds its own
services to `/etc/services` for a moment, and checks in which order they start, stop and come back.
`tests/hwtest.py` logs in with the keyboard (a wrong password too), and kills
the login screen, the desktop, the session manager and init in turn. It also
logs out, restarts, shuts down and presses the power button.
