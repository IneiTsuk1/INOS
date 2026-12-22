# The desktop

This is the desktop as it is now, inside the kernel. [gui.md](gui.md) says
how it is moving out to programs, and what is ready.

What the "Graphics, window manager and desktop" items of the review
changed (61–64, and the toolkit half of 65), and how the pieces fit.

```
 programs        user/lib/ui.c (toolkit)  ->  window_map / window_update / window_resize
                                                    |  mmap(MAP_SHARED) of the window
 system calls    syscall.c: window, draw, event, window_update, window_resize
                                                    |
 compositor      wm.c: windows, damage, focus, taskbar, resize, minimise
                                                    |  rectangles that changed
 drawing         gfx.c (+ font.c)  ->  back buffer  ->  framebuffer (write-combining)
```

## Booting to the desktop

The desktop is the first thing people see. The kernel's command line
(`limine.conf`) decides:

| Command line | Boots to |
| --- | --- |
| nothing | the desktop, with the terminal minimised |
| `text` | the shell on the whole screen, with the kernel's messages |
| `selftest` | the self-test |

- **Quiet boot:** the boot menu is hidden (`quiet: yes`); a key in the first
  2 seconds shows it. The console starts paused and `gfx_boot_splash` draws a
  picture. The messages still go to the serial port, and are kept: scroll back
  in the terminal (Page Up) to read them.
- **When there is no desktop:** without a root file system, or if the desktop
  cannot start, the console takes the screen and shows the messages.
- **Kernel panics:** `console_take_over` stops all other drawing and puts the
  text on the whole screen. Before, a panic under the desktop only reached the
  serial port, and the screen just froze.

## The start menu

The `inos` button or the Windows key (PS/2 or USB) opens it. The mouse works,
and so do the up and down arrows, Enter and Esc. The programs come from
[`/etc/desktop.menu`](../root/etc/desktop.menu), read when the desktop starts:

```
Label = program arguments
```

Programs that are not on the disk are left out. The desktop's own entries
(Terminal, Clock, Text console, Restart, Shut down) follow them. `menu.c`
knows the entries and starts programs; `wm.c` draws the menu. Entries that
wait for the disk run in a thread of their own, so the desktop never stops.

There is no login on the desktop yet: like the kernel shell, it is root's, and
so are the programs its menu starts.

## Faster compositing (item 61)

The compositor (`wm.c`, one thread, up to 100 frames a second) only
draws when something changed, and only the rectangles that changed:

- Damage is a list of up to 32 rectangles. A new one that overlaps
  another is joined to it when their union costs little more than the
  two; when the list is full, the pair whose union adds least is joined.
  Moving a window a few pixels is one rectangle, two far corners stay two.
- A rectangle wholly inside a window's drawing area is drawn with one
  copy from that window, skipping the wallpaper and every window below.
  A program redrawing its own window costs exactly the pixels it changed.
- Windows that do not overlap a rectangle are skipped. The resize outline
  damages only its four edges.
- Rows are copied with `memcpy` (8 bytes at a time) into the back buffer
  and from there to the write-combining framebuffer (item 48).

`gfx stats` prints the frames and rectangles in the last second, the
pixels composed, and the draw time per frame (average and worst, from the
TSC), and how many rectangles took the one-copy path.

## Shared window buffers (item 62)

A program's window keeps its pixels in whole, contiguous pages from the
page allocator, wrapped in a memory object (`mem_object_for_frames` in
`shm.c`). The program maps the window's descriptor with
`mmap(MAP_SHARED)` (`window_map` in the library), draws straight into the
pixels, and calls `window_update(window, x, y, w, h)` for the part that
changed. Nothing is copied through a system call. `window_draw` still
works: it copies a whole picture into the same pages.

The pages are reference-counted. Closing the window, ending the program or
resizing lets go of them, and the last mapping to go frees them.

## Window management (item 63)

- **Moving:** drag the title bar, as before.
- **Resizing:** windows that ask for it (`WINDOW_RESIZABLE`, and the
  terminal) have a corner at the bottom right. Dragging it shows an
  outline, and letting go resizes:
  - The terminal is resized at once, and the console reflows to the new
    number of columns and rows.
  - A program is sent `EVENT_RESIZE` with the new size. It calls
    `window_resize`, which gives it new pages (what fitted of the old
    picture is copied), and maps them again.
- **Minimising:** the `_` box hides a window. Its button on the taskbar
  (the top bar, one button per window, in the order they opened) brings
  it back. Clicking the button of the window with the keys minimises it.
  Clicking any other button brings that window to the front.
- **Focus:** the top window that is not minimised gets the keys, and its
  frame is blue. Programs are told with `EVENT_FOCUS` (`key` 1 or 0).
  Typing on the serial console always goes to the shell.
- **From the shell:**
  - `windows` lists the windows (size, shared, resizable, minimised, focus).
  - `windows minimise|restore|raise W`, `windows move W X Y` and
    `windows resize W WIDTH HEIGHT` manage a window by its number or title.

## Better text (item 64)

The console, window titles, the shell's drawing commands and programs all
use the Spleen 8x16 font (BSD 2-clause). `get-deps.sh` downloads it and
`tools/bdf_to_c.py` turns it into `src/font8x16.h`. The console is now 8x16
pixels per character, so a 1280x800 screen shows 160x50 characters. The
desktop terminal opens at 80x24. Glyphs are drawn a row at a time, not one
small rectangle per font pixel.

If you already have a checkout, run `./get-deps.sh` again to get the font.

## The toolkit (item 65, first half)

`user/lib/ui.h` provides labels, buttons, one-line text boxes, lists
(with scrolling and double-click) and a menu bar with drop-down menus.
They are drawn into the window's shared pixels, and each change shows
only that widget.

- **Keys:** Tab moves between widgets. Enter presses a button or opens a
  list's line. A text box edits with the arrows, Home, End, Backspace and
  Delete.
- **Your loop:** `ui_wait` says what happened (clicked, entered, selected,
  opened, menu item, resized, closed).
- **Example:** `wintest ui N` is a small program built with it.

The file manager app is left for later.

## Tests

- **`run wintest` (self-test):** maps a window's pixels, updates parts of
  them, checks focus events, that `window_draw` lands in the same pages,
  and that resizing keeps what fits and leaves old mappings valid.
- **The self-test also:**
  - resizes, minimises, restores, moves and raises windows with the
    `windows` command, including a program that accepts `EVENT_RESIZE`;
  - checks `gfx stats`.
- **`tests/hwtest.py`, boot:** the splash, the desktop starting by itself, the
  start menu with the mouse and with keys, and Shut down.
- **`tests/hwtest.py`, windows:** drives the desktop with QEMU's absolute pointer
  and keys, and checks the screen with `screendump`:
  - a toolkit window's pixels reach the screen;
  - typing into its text box and clicking its button reach the program;
  - dragging its corner resizes it;
  - the minimise box and the taskbar work.
