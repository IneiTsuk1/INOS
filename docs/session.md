# Booting, logging in and shutting down

After the kernel has found the hardware and mounted the disks, programs run
the machine:

```
 kernel            src/main.c, src/init.c: start /bin/init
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
gets that list instead.

## Services

`/etc/services` lists what init runs in the background, one a line:

```
NAME = WHEN PROGRAM ARGUMENTS
```

| WHEN | Started |
| --- | --- |
| `boot` | with the machine |
| `desktop` | the same, but not in recovery mode |
| `manual` | when `service start NAME` asks |

To start one with less than root has, put `/bin/caps run` before it ([security.md](security.md#capabilities)).

- **What a service prints** goes into the system log, and the service `log` keeps that on the disk
  ([logging.md](logging.md)): `logs -p httpd`.
- `service` lists them, and `service start|stop|restart NAME` manages one. Only
  root (`CAP_SERVICES`) may do that. `service start httpd` starts the web server.
- **One that fails or crashes** starts again after a moment. After five times
  within a minute of starting, init gives up on it. One that ends with exit code
  0 is done.
- **Asking init** is for many at once: a program that connects to init and says nothing keeps
  nobody waiting.
- **Stopping one** sends `SIGTERM`, and `SIGKILL` after 8 seconds.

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
2. init ends the services, the last one in the list first.
3. The kernel writes everything to the disks, and switches off or restarts.

If init does not manage that in 20 seconds, the kernel goes on without it.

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
  no lock screen.
- Services start all at once. None can say that it needs another one first.

## Tests

The self-test starts and stops services, and the desktop as root.
`tests/hwtest.py` logs in with the keyboard (a wrong password too), and kills
the login screen, the desktop, the session manager and init in turn. It also
logs out, restarts, shuts down and presses the power button.
