# The GUI architecture

Where the desktop is going, and how far it is. [desktop.md](desktop.md)
describes the desktop as it is today.

| Layer | What is in it | Runs as |
| --- | --- | --- |
| Session | Init, background services, login, starting the desktop | programs |
| Desktop environment | Wallpaper, top bar, dock, launcher, desktop icons, quick settings, notifications, settings | programs |
| Applications | File manager, editor, terminal, system monitor, browser | programs |
| Toolkit and graphics libraries | Widgets, fonts, drawing, the window API | library (`user/lib`) |
| Display server | Windows, input, composition, display management | one program |
| Kernel interfaces | The screen, input events, shared memory, channels | kernel |

The rules:

- The kernel manages memory and hardware, and lends the display and input to
  one program. It knows nothing about windows.
- The display server is an ordinary program. If it crashes, the kernel and
  the disks are fine, and the session manager starts it again.
- Applications talk only to the display server, through the library. A
  program draws in shared memory, so its pixels are never copied through a
  system call.
- The bar, dock and launcher are clients of the display server too, so they can
  be changed or replaced without touching it.

## Stages

1. **Kernel interfaces** (done): the display, full input events with the
   mouse wheel and key releases, and channels.
2. **Display server** (done): `/bin/desktop` does what the kernel's window
   manager did: windows, stacking, focus, moving, resizing, minimising,
   damage. The library's window calls kept their shapes, so programs did not
   change. The terminal is a program, on a pseudo-terminal. The bar, the
   dock and the launcher followed in stage 6.
3. **Init and session manager** (done): the kernel starts `/bin/init`, which
   runs the background services and the session manager. That shows the login
   screen, and runs the desktop as the user who logged in. Crashed desktops and
   services start again, and programs close before the machine goes off
   ([session.md](session.md)).
4. **Foundation** (done): UTF-8 text, a font renderer, themes, more widgets,
   dialogs, the clipboard, the mouse wheel, drag and drop, and the same frame
   around every window ([desktop.md](desktop.md)). The application API is
   stable from here ([gui-api.md](gui-api.md)).
5. **Window management** (done): maximise and restore, snapping, keyboard
   shortcuts, a window switcher, workspaces, icons, windows that follow while
   they are resized, and frame pacing ([desktop.md](desktop.md#window-management-item-63)).
   With a graphics card that inos knows, the desktop has the size that the monitor
   likes ([graphics.md](graphics.md)). Choosing another, and several monitors, are left.
6. **Desktop environment**, in the Aurora design. The look is done
   ([desktop.md](desktop.md#the-look-aurora)): colours, glass, round windows,
   wallpaper and icons. So are the top bar, the dock and the launcher with search,
   as programs ([desktop.md](desktop.md#the-bar-the-dock-and-the-launcher)). So are quick
   settings, notifications, the Settings program, animations and wallpapers that
   change ([desktop.md](desktop.md#quick-settings-notifications-and-settings)), and icons on
   the wallpaper ([desktop.md](desktop.md#the-icons-on-the-wallpaper)). Left: Wi-Fi,
   Bluetooth and brightness, which need drivers.
7. **Applications** (started, [apps.md](apps.md)): apps are packages with a manifest and
   permissions. Files, the Text Editor, the Image Viewer, the Calculator, the
   System Monitor, Disks, Network and Applications, which installs and removes them, are done. So is the Web Browser, for `https` and `http` pages ([tls.md](tls.md)).

The foundation comes after the display server because the clipboard, drag
and drop, focus and decorations all live in it.

## What the kernel offers

### The display (`kernel/drivers/graphics/display.c`)

`display_open` lends the screen, the keyboard and the mouse, all at once, to
one program running as root. That program can pass the descriptor on, as the
session manager does to the desktop, which is not root.

- **Drawing:** `display_map` gives a picture in RAM, not the framebuffer
  itself: reading it back is fast, and a GPU driver can replace what is
  behind it. `display_show` shows the parts that changed, all at once, and
  `display_cursor` moves the pointer, which the graphics card or the kernel draws on top.
  A card that can draw does so with `display_draw` ([graphics.md](graphics.md#drawing-by-the-card)).
- **Input:** reading the descriptor gives `struct input_event`s, and `poll`
  wakes at once. A key event has the key's USB usage number (the same on
  every keyboard and layout), whether it went down, up or repeated, the
  modifiers held, and the character it types. A mouse event has the position,
  the buttons and the wheel. If the server is slow, mouse movements in a row
  become one, but no wheel step, button or key is lost to that.
- **Letting go:** closing it, ending or crashing brings the console back. A
  kernel panic takes the screen from it ([panics.md](panics.md)).

While a program has the display, every key goes to it, Ctrl+C too. The serial
console still reaches the shell.

### Channels (`kernel/ipc/channel.c`)

A server listens on a name such as `/display`; clients connect. Messages
arrive whole and in order, and one can carry an open file. That is how a
client hands over its window's pixels: shared memory whose name it has
already removed, so nobody else can open it. `channel_peer` tells the server
which process and user it talks to, on the kernel's word. A server should use
`O_NONBLOCK`, so a client that stops reading cannot stop everyone.

### Shared memory that cannot shrink (`kernel/ipc/shm.c`)

An object has an owner and a mode, as a file has, so a name that another user's program
guesses does not give it the memory.

`fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK)` promises that a shared memory object
will never get smaller. Without that, a client could cut off the memory that
the server is reading, and crash it.

### Pseudo-terminals (`kernel/ipc/pty.c`)

`openpty` makes a terminal with a program at the other end instead of a screen
and a keyboard. Between the two sits what a Unix terminal does: collecting a
line, showing what is typed, and turning Ctrl+C into a signal.

### Starting init (`kernel/core/init.c`)

The kernel starts `/bin/init`, and asks it to end everything before the machine
goes off. It knows nothing else about the desktop.

## How programs talk to the server

`user/lib/ui/display_protocol.h` is the whole protocol. One channel is one window:
a program connects to `/display`, sends the title, the size and its pixels, and
gets the window's number back. Then it sends "this part changed" or new pixels
of another size, and receives events. Closing the channel closes the window.
Programs use the calls in `inos.h` (`window_create`, `window_map`,
`window_update`, `window_event` ...), which speak this for them. Both are stable:
[gui-api.md](gui-api.md) says what that means.

## Try it

Start inos with `make run TESTS=1`, which has the test programs. `run displaytest` checks the display and channels, after leaving the desktop with
`desktop`. `run displaytest serve 30` is a very small display server with one
client in a process of its own: click the blue rectangle, turn the wheel, and
press Escape to end it. `tests/hwtest.py` does the same with QEMU's keyboard
and mouse, and kills the server to see the console come back.
