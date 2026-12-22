# The GUI architecture

Where the desktop is going, and how far it is. [desktop.md](desktop.md)
describes the desktop as it is today, inside the kernel (`src/wm.c`).

| Layer | What is in it | Runs as |
| --- | --- | --- |
| Desktop environment | Taskbar, launcher, notifications, settings, login | programs |
| Applications | File manager, editor, terminal, system monitor, browser | programs |
| Toolkit and graphics libraries | Widgets, fonts, drawing, the window API | library (`user/lib`) |
| Display server | Windows, input, composition, display management | one program |
| Kernel interfaces | The screen, input events, shared memory, channels | kernel |

The rules:

- The kernel manages memory and hardware, and lends the display and input to
  one program. It knows nothing about windows.
- The display server is an ordinary program. If it crashes, the kernel and
  the disks are fine and the text console is back.
- Applications talk only to the display server, through the library. A
  program draws in shared memory, so its pixels are never copied through a
  system call.
- The taskbar and launcher are clients of the display server too, so they can
  be changed or replaced without touching it.

## Stages

The kernel's window manager keeps working until the display server does
everything it does. New window features go in the display server only, so
that nothing is written twice.

1. **Kernel interfaces** (done): the display, full input events with the
   mouse wheel and key releases, and channels.
2. **Display server:** what `wm.c` does today, as a program: windows,
   stacking, focus, moving, resizing, minimising, damage. The library's window
   calls keep their shapes and talk to it instead, so programs need no
   change. The terminal becomes a program, which needs pseudo-terminals. Then
   `wm.c` and system calls 201-203, 206 and 207 go.
3. **Foundation:** the stable application API, UTF-8 text and a font
   renderer, themes and standard decorations, more widgets, dialogs, the
   clipboard, and drag and drop.
4. **Window management:** maximise and restore, snapping, keyboard shortcuts,
   workspaces, application icons, smoother resizing, and frame pacing.
   Changing the resolution and several monitors need a display driver first:
   the screen today is the one framebuffer the bootloader set up.
5. **Desktop environment:** taskbar, launcher, notifications, settings, and a
   login screen, so that the desktop no longer runs as root.
6. **Applications:** file manager, editor, system monitor, and last a browser.

The foundation comes after the display server because the clipboard, drag
and drop, focus and decorations all live in it.

## What the kernel offers now (stage 1)

### The display (`src/display.c`)

`display_open` lends the screen, the keyboard and the mouse, all at once, to
one program running as root.

- **Drawing:** `display_map` gives a picture in RAM, not the framebuffer
  itself: reading it back is fast, and a GPU driver can replace what is
  behind it. `display_present` shows the parts that changed, and
  `display_cursor` moves the pointer, which the kernel draws on top.
- **Input:** reading the descriptor gives `struct input_event`s, and `poll`
  wakes at once. A key event has the key's USB usage number (the same on
  every keyboard and layout), whether it went down, up or repeated, the
  modifiers held, and the character it types. A mouse event has the position,
  the buttons and the wheel. If the server is slow, mouse movements in a row
  become one, but no wheel step, button or key is lost to that.
- **Letting go:** closing it, ending or crashing brings the console back. A
  kernel panic takes the screen from it (`console_take_over`).

While a program has the display, every key goes to it, Ctrl+C too. The serial
console still reaches the shell.

### Channels (`src/channel.c`)

A server listens on a name such as `/display`; clients connect. Messages
arrive whole and in order, and one can carry an open file. That is how a
client hands over its window's pixels: shared memory whose name it has
already removed, so nobody else can open it. `channel_peer` tells the server
which process and user it talks to, on the kernel's word. A server should use
`O_NONBLOCK`, so a client that stops reading cannot stop everyone.

## Try it

`run displaytest` checks all of the above, after leaving the desktop with
`desktop`. `run displaytest serve 30` is a very small display server with one
client in a process of its own: click the blue rectangle, turn the wheel, and
press Escape to end it. `tests/hwtest.py` does the same with QEMU's keyboard
and mouse, and kills the server to see the console come back.
