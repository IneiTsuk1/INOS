# The desktop

The desktop is a program, `/bin/desktop`. It is the display server: it has
the screen, the keyboard and the mouse, and manages every program's windows.
The session manager starts it for each user who logs in, and as that user
([session.md](session.md)). [gui.md](gui.md) says why, and what comes next.

```
 programs         terminal, clock, files ...   +  user/lib/ui/ui.c (toolkit)
                        |  window_create, window_map, window_update, window_event
 library          user/lib/ui/window.c
                        |  one channel for each window (display_protocol.h),
                        |  and the window's pixels in shared memory
 display server   /bin/desktop (user/desktop/desktop): windows, damage, focus,
                        |  moving, resizing, minimising, the glass
                        |  display_show, display_cursor, struct input_event
 kernel           display.c -> gfx.c -> graphics card, or framebuffer
```

| File in `user/desktop/desktop` | What it does |
| --- | --- |
| `main.c` | Starts, waits for something to happen (`poll`), stops |
| `clients.c` | The programs' channels, and what may be asked on them |
| `windows.c` | The pile of windows, and which one has the keys |
| `frames.c` | What is around a window: title bar, boxes, borders |
| `compose.c` | What changed on the screen, and drawing it again |
| `input.c` | The mouse and the keyboard |
| `shortcuts.c` | The desktop's own keys, and the window switcher |
| `glass.c` | Blurred glass, and shadows |
| `card.c` | The same by the graphics card, if it can draw ([graphics.md](graphics.md#drawing-by-the-card)) |
| `panels.c` | Where the icons, the bar, the dock and the other panels are, and their mouse and keys |
| `animate.c` | Fading in and out |
| `wallpaper.c` | The picture behind everything, by the time of day |
| `notices.c` | The notifications |
| `drag.c` | What is dragged from one window to another |
| `clipboard.c` | What was copied |
| `shell.c` | Starting programs, and the panels again when they end |

## Booting to the desktop

The login screen is the first thing people see, and then their desktop
([session.md](session.md)). The kernel's command line
(`limine.conf`) decides:

| Command line | Boots to |
| --- | --- |
| nothing | the login screen |
| `recovery` (or `text`, its old name) | the shell on the whole screen, with the kernel's messages |
| `selftest` | the self-test |

- **Quiet boot:** the boot menu is hidden (`quiet: yes`); a key in the first
  2 seconds shows it. The console starts paused and `gfx_boot_splash` draws a
  picture. The messages still go to the serial port, and are kept: leave the
  desktop (recovery mode in the boot menu, or `service stop session` as root) and scroll back with Page Up.
- **When there is no desktop:** without a root file system, or if the desktop
  cannot start, the console takes the screen and shows the messages.
- **Kernel panics:** the report takes the whole screen, whoever has it
  ([panics.md](panics.md)).
- **If the desktop crashes** or is killed, the session manager starts it again.

`desktop` in the kernel's shell ends the session manager and the desktop, and
gives back the text console. It also starts them: `desktop` with the login
screen, `desktop USER` straight as that user (that shell is root's anyway).

## The bar, the dock and the launcher

Programs that the desktop starts, as the user who logged in. If one ends,
it is started again (unless it ends three times within 5 seconds of starting), and the
windows and shortcuts work without it.

- **The bar** (`user/desktop/topbar.c`), along the top: the INOS button for the launcher,
  the title of the window with the keys, the date and time, and the four
  workspaces. At the right is the button for quick settings, with a dot while
  there is a notification that you have not seen.
- **The dock** (`user/desktop/dock.c`), at the bottom: a button for the launcher, the
  programs in [`/etc/dock`](../root/etc/dock), and after a line the other open windows
  of this workspace. A mark shows what is open, a longer blue one what has the
  keys. A click starts the program, brings its window to the front, or minimises it;
  with several windows, each click shows the next. Windows that fill the screen or a
  part of it end above the dock, and so do new ones, also if they opened before the
  dock was there; others can go under it.
- **The launcher** (`user/desktop/launcher.c`): the INOS button, the first button in the
  dock or the Windows key (PS/2 or USB) opens it. Type to search, choose with the
  arrows or the mouse, Enter starts, Esc clears the search and then closes. At the
  left are Log out, Sleep, Restart, Shut down, and for root in recovery mode Text console; the search
  finds those too.

The launcher has the installed apps ([apps.md](apps.md)), looked up each time it opens, and the
programs in [`/etc/desktop.menu`](../root/etc/desktop.menu). That file and `/etc/dock` have one program a line:

```
Label = program arguments
name
```

The second form is the short name of an installed app.

Programs that are not on the disk are left out. Terminal and Clock are always
in the launcher; "Clock" brings back the one there is.

**How they work:** a panel is a window without a frame (`user/lib/ui/panel.h`), whose
pixels have alpha. The server puts glass under them (not under the icons below, or their menu),
because only it knows what is behind. When a window, the workspace or the notice changes, it sends `PANEL_CHANGED`,
and the panel asks for the list again. It only takes panels, and their requests,
from root's programs and those of the user whose desktop it is.
`windows panels` shows where they are.

## The icons on the wallpaper

`user/desktop/icons.c`, one more of those programs. It shows your home, your trash, and what
is in the `Desktop` folder in your home directory, which it makes if it is not there.
They are in columns from the top left, folders first and then by name; if there is no
room for them all, the last one opens the folder.

- **Open:** a double click or Enter. Folders open in Files, and files in the app for
  them. Files also opens for a package or a program, with it chosen, and asks before
  it installs or runs that.
- **Choose:** a click, with Ctrl several, Ctrl+A all files, or the arrows. A click on
  the wallpaper or an icon takes the keys from the window that had them; a click on a
  window gives them back.
- **Drag** files to a window, on a folder or on the trash, and from a window to the
  wallpaper, which means the `Desktop` folder. They are moved, or copied with Ctrl. If
  the name is there already, the new one becomes "name (2)": nothing is replaced.
- **Delete** puts what is chosen in the trash.
- **Rename** in place: F2, or another click on the name of what is chosen. Enter or a click
  beside it keeps the new name, Esc the old one.
- **Cut, copy and paste** with Ctrl+X, C and V, also to and from Files.
- **The right button** has a menu that looks like those in Files: cut, copy, rename, delete, open,
  open with, show in Files, copy as path; and beside the icons refresh, paste, a new folder or text
  file, the folder in Files, a terminal there, the wallpaper, and whether the icons show.

The icons cannot be put in places of
your own.

The server gives this panel the mouse on all of the wallpaper, but it only draws and
keeps in memory the columns with icons. Its menu is a second panel, because it must
be above the windows. The toolkit draws it (`ui_menu.c`), so it has no glass, and where nothing is
drawn the mouse goes through it. What is dropped is moved by a child process, so that a long copy
does not stop the icons.

## Quick settings, notifications and Settings

- **Quick settings** (`user/desktop/quick.c`): the button at the right of the bar, or
  Windows+A. Dark colours, quiet, and animations on or off; the volume; the
  machine's address; and the newest notifications. A click on one shows the window
  of the program that sent it, and forgets it.
- **Notifications** (`user/desktop/toast.c`): a new one pops up at the top right for 6
  seconds, unless Quiet is on. The desktop says there when a program
  crashes or cannot start. Any program of the user's or root's can send one with
  `notify(title, text, icon)`, also without a window. The server keeps the newest 20.
  An app that does without some permission is shown under its own name, and has at most five.
- **Settings** (`user/desktop/settings/`): in the launcher, in quick settings, or
  Windows+I. See [below](#the-settings-program).

What you choose is saved in text files in your home directory, which can be
edited by hand too: `.theme` ([below](#themes)), `.defaults`
([which app opens what](apps.md#which-app-opens-what)) and `.desktop`. What they do not
say comes from [`/etc/theme`](../root/etc/theme) and [`/etc/desktop`](../root/etc/desktop):

```
wallpaper = dynamic      by the time of day, or the path of a .bmp file
animations = on
icons = on               off: none on the wallpaper
quiet = off
volume = 100
```

### The Settings program

At the left are you, a search and six sections; at the right is a page of cards. A card has
a switch or a button, or leads to another page or program.

| Section | What is there |
| --- | --- |
| System | Sound, Notifications, Storage (how full each disk is; leads to Disks), About |
| Network & internet | The connection and its addresses; leads to Network |
| Personalisation | Background, Colours (light or dark, the accent), the icons on the desktop |
| Apps | Leads to Applications; Default apps: which app opens each kind of file |
| Accounts | Your password. With root's password: add and remove people, and change their passwords |
| Accessibility | Text size, animations |

- **Search:** "Find a setting" knows other words too, such as "wallpaper" or "font". Enter
  opens the first that it finds.
- `settings PAGE` opens at a page, by its title: `settings Background`.
- **Accounts** changes nothing itself. It runs `passwd` as you, and `adduser`, `passwd` and
  `deluser` as root through `/bin/su` ([security.md](security.md)). Passwords go to them
  through a pipe, never on a command line, which others could see.
- **The source:** `main.c` has the window, the sections and the search; each other file has some
  pages. A page is a `struct page` (`pages.h`): `add` its widgets, `show` them where they
  belong, `act` when something happens. A new one needs a line in `pages` and one in `index`.

**How a change reaches everyone** (`user/lib/system/settings.h`): the program that changed
something writes the file and sends `DISPLAY_SETTINGS`. The server reads the files
again and sends `EVENT_THEME` to every window. `window_event` reads the theme
again when that comes, so a program only has to draw; `ui_wait` does that too.

**An app's own settings** are kept by the server: `DISPLAY_SETTING` asks for one or changes it, and
the answer is a `DISPLAY_ANSWER` ([app-api.md](app-api.md#settings)). They are in `~/.settings/NAME`.

**The volume** is `/dev/volume`, 0 to 100. It works on the samples
(`kernel/drivers/audio/sound.c`), so it is the same with every sound card. Quick settings set it to the saved
value when the desktop starts.

**The wallpaper** is night, aurora at dawn and dusk, or day, and goes from one to
the next in 12 steps. `tools/make_wallpaper.py` makes all three; they are in
`/pictures/wallpapers`, where Settings finds any other .bmp file too.

**Animations:** windows fade in 0.15 seconds when they open, close, are minimised
or come back; panels also move a little. Only the picture fades: a window that opens has
the mouse and the keys at once, and one that closed is gone. What still shows
of it is a copy.

## The terminal

`/bin/terminal [PROGRAM ARGS...]` is a window with a shell in it: `/bin/sh`,
or the program it is given. The window closes when that ends, and closing the
window ends what runs in it (`SIGHUP`).

- **It is not the kernel's shell.** Commands that are part of the kernel
  (`ps`, `ping`, `edit`, `lspci`, `prof`, `shutdown` ...) are on the text
  console and the serial port, as before.
- **Editing:** `/bin/sh` edits lines there as the kernel's shell does: arrows,
  history, Ctrl+R, Tab for commands and files (`user/lib/ui/lineedit.c`).
- **Copy and paste:** drag over text, or double-click a word, then
  Ctrl+Shift+C. Ctrl+Shift+V pastes. Without Shift, those keys go to the program.
- **Drag and drop:** selected text can be dragged to another window. Text dropped
  on the terminal is typed there, and files as their quoted names.
- **Output:** colours and cursor movement by ANSI escape sequences, and the
  mouse wheel, Page Up and Page Down for what scrolled away. Resizing the window tells the program
  the new size (`SIGWINCH`).
- **Underneath** is a pseudo-terminal (`openpty`, `kernel/ipc/pty.c`): the shell sees
  a terminal, and Ctrl+C, Ctrl+D, Backspace and hidden passwords work as on any
  Unix. `ptytest` checks it.

## Faster compositing (item 61)

The display server (one thread, up to 60 evenly spaced frames a second) only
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
- A blur needs everything under the glass. So a rectangle that overlaps the dock,
  the launcher or the switcher goes around it, and that piece of glass is
  drawn whole, once, at the end.
- Rows are copied with `memcpy` into the display's picture. When the frame is
  complete, `display_show` shows all its changed parts: the graphics card
  fetches them ([graphics.md](graphics.md)), or without one the CPU copies them to the
  write-combining framebuffer (item 48).
- A graphics card that can draw does all of this itself, for the same rectangles in the same order. The desktop then only
  draws what changed inside a window, a frame or a panel.

`windows bench` measures how fast the CPU and the graphics card draw ([graphics.md](graphics.md#how-fast-is-it)).
`windows stats` (or `gfx stats` in the kernel's shell) prints the frames and rectangles in the last second, the
pixels composed, and the draw time per frame (average and worst, from the
TSC), and how many rectangles took the one-copy path.

## Shared window buffers (item 62)

A window's pixels are shared memory that the program makes itself. The library
does that in `window_create`: `shm_open`, `ftruncate`, take the name away, and
send the descriptor over the channel. The program draws straight into the
pixels (`window_map`), and calls `window_update(window, x, y, w, h)` for the
part that changed. No pixels are copied through a system call or a channel.
`window_draw` still works: it copies a whole picture into the same memory.

The server must not trust that memory. A program could make it smaller after
sending it, and the server would crash on the missing pages. So it only takes
memory that is large enough and sealed with `F_SEAL_SHRINK` (`fcntl`), which
nobody can undo, and maps it read-only.

The memory is reference-counted: the last mapping to go frees it.

## Programs that misbehave

- **One that hangs** stops only its own window. The server never waits for a
  program: events it does not read are kept (64 for each window; mouse
  movements in a row become one), and then dropped.
- **One that sends nonsense** loses its window. Every size and position is
  checked first.
- **One that crashes** loses its windows, because its channels close.
- **One that takes all it can get** cannot keep others out. There is room for 27
  channels, but only 18 windows, so the bar, the dock and the `windows` command always
  get one. A channel without a window gives way to a new one when all are taken, an
  app's before that of a program which may manage windows.
- **Other programs' windows:** listing and managing them (`windows`) is for
  root and the user whose desktop it is, and not for an app with less than all rights. A program only ever hears of its own.

`wintest` tries each of these, and `winstress` many at once.

## Window management (item 63)

- **Moving:** drag the title bar, as before.
- **The frame** is the same around every window, and drawn by the server
  (`frames.c`). A dialog has no minimise box, since it goes with its window.
  The boxes light up under the pointer and work when the button is let go, so a
  wrong press can be taken back by moving away. `window_title` changes the title.
- **Resizing:** windows that ask for it (`WINDOW_RESIZABLE`) can be dragged by
  every edge and corner, from 4 pixels outside the frame too; the opposite edge
  stays. The bottom right corner shows a grip. The outline is under the pointer
  at once, and the window follows as fast as its program draws: it is sent one
  `EVENT_RESIZE` at a time, with the newest size. It calls `window_resize`, which
  makes new pixels (what fitted of the old picture is copied), and maps them
  again.
- **Maximising:** the middle box, or a double click on the title. Again brings
  back the old size and place, and so does dragging the title away.
- **Snapping:** drag a title bar to the left or right edge of the screen for that
  half, to a corner for a quarter, or to the top for the whole screen. An
  outline shows where it will go.
- **In one step:** a window that gets a new place and size keeps the old ones
  until its program has drawn the new size.
- **Workspaces:** there are four, with a button each at the right of the bar.
  The dock shows the windows of the one you see. A window goes to another
  with its dialogs.
- **Icons:** a window has the icon in `/icons` with its program's name, or the
  one that `window_icon` chooses. `tools/make_icons.py` draws them.
- **Minimising:** the `_` box hides a window. Its place in the dock brings it
  back, and minimises the window with the keys.
- **Focus:** the top window that is not minimised gets the keys, and its
  title is dark on a brighter frame with a blue line around it. Programs are told with `EVENT_FOCUS` (`key` 1 or 0).
  Typing on the serial console always goes to the kernel's shell.
- **From a shell** (the terminal's or the kernel's):
  - `windows` lists the windows (size, resizable, minimised, focus).
  - `windows minimise|maximise|left|right|restore|raise W`, `windows move W X Y`
    and `windows resize W WIDTH HEIGHT` manage a window by its number or title.
  - `windows workspace N` shows a workspace, `windows workspace N W` moves a window there.

### Keys

| Keys | What they do |
| --- | --- |
| Windows key | The launcher |
| Windows+A | Quick settings |
| Windows+I | Settings |
| Alt+Tab, Alt+Shift+Tab | Choose a window: hold Alt, and let go on the one you want. Esc: none |
| Alt+F4 | Close the window |
| Windows+Up | Maximise; from a half, a quarter |
| Windows+Down | Back to its own size, then minimise |
| Windows+Left, Right | That half of the screen |
| Windows+D | Minimise every window; again brings them back |
| Windows+1 to 4 | Show a workspace |
| Windows+Shift+1 to 4 | Send the window to a workspace |
| Ctrl+Alt+Left, Right | The workspace before or after |
| Ctrl+Alt+T | A new terminal |

Programs never get these, nor any other key pressed with the Windows key.

### Moving pictures

A program that animates calls `window_frame` after drawing each picture, and
draws the next when `EVENT_FRAME` comes. It then draws exactly as often as the
desktop does (60 times a second at most), and once a second while its window is
hidden. The screen has no signal for when it is
refreshed, so pictures can still tear.

## Text and fonts

All text is UTF-8. `user/lib/ui/utf8.h` reads and writes it for the toolkit, the
terminal and the shell's line editor: a cursor moves over whole characters,
Backspace takes one away, and a byte that is not UTF-8 shows as one unknown
character.

| Font | Used for | From |
| --- | --- | --- |
| DejaVu Sans, `/fonts/DejaVuSans.ttf` | Window titles, the bar, the dock, the launcher, the toolkit, the login screen | `user/lib/ui/font.c` |
| Spleen 8x16 | The kernel's console, the terminal, `text` in `gui.h` | `kernel/drivers/console/font8x16.h`, and `kernel/drivers/console/font8x16_more.h` for what is beyond ASCII |

`user/lib/ui/font.h` draws a TrueType font at any size, with soft edges:

- **Drawing:** `font_draw`, or `font_draw_in`, which ends text that does not
  fit with "…". **Measuring:** `font_width`, `font_height`, and `font_position`
  for the character under the mouse.
- **How:** each edge of a letter's outline adds the exact part of every pixel
  that it covers. Letters start at quarters of a pixel, so that their distances
  are even, and small letters are fitted to a whole number of pixels in
  height, so that their tops are sharp. Drawn letters are kept.
- **Damaged files:** every read of the font file is checked, so a broken font
  gives strange letters at worst.
- **No font file:** text shows in the 8x16 font instead.
- **Not done:** right-to-left scripts, joining letters (Arabic, Hindi), and
  characters from a second font when this one lacks them.

`get-deps.sh` downloads both fonts. If you already have a checkout, run it
again. There is no keyboard layout for accents yet, so for now they come from
files and programs, not from keys.

## The look: Aurora

| Colour | | Used for |
| --- | --- | --- |
| Midnight | `#101827` | Dark backgrounds, the tint of glass, text on light ones |
| Frost | `#EDF2FA` | Light backgrounds, text on dark ones |
| Aurora Blue | `#478BDE` | What has the keys, and what is chosen |
| Violet | `#8876D9` | Icons and the wallpaper |
| Ice | `#A9DDF5` | The light along the edge of glass |
| Mint | `#71D6BD` | Icons and the wallpaper |

- **Glass** (`user/desktop/desktop/glass.c`) is only for what floats above the windows:
  the bar, the dock, the launcher and the switcher. It is a blur of what is behind it,
  with a tint, a faint reflection along the top, and light along the edge. What
  programs draw, and their frames, are solid: that must stay easy to read.
- **The blur** works on squares of 4x4 pixels, and looks at nothing outside the
  glass. The bar's is made once, when the desktop starts, because only the
  wallpaper is ever under it.
- **Windows** have round corners and a soft shadow, but not while they fill the
  screen. The drawing area's bottom corners
  are cut round as well, so programs should keep nothing important in the last
  7 pixels there.
- **The wallpaper** is drawn by `tools/make_wallpaper.py` when the disk is built,
  and scaled to fill the screen. Any 24- or 32-bit `.bmp` file in
  `/pictures/wallpapers` can be chosen in Settings.

## Themes

The toolkit, window frames, bar, dock, launcher, clock and login screen take
their colours and text size from one place, `user/lib/ui/theme.h`. `/etc/theme` is for
everyone, and `.theme` in a home directory changes it for one user:

```
base = dark
accent = #16a34a
text_size = 14
```

`base` is `light` or `dark`, and `text_size` is 10 to 15 pixels. The names of all
the colours are in `theme.h`. A change in Settings shows at
once; after one by hand, start programs again, or log out and in. The login screen only uses `/etc/theme`.

## The toolkit (item 65)

`user/lib/ui/ui.h` draws widgets into the window's shared pixels, and each change
shows only that widget. `user/tests/widgets.c` has every
one of them, and is the example to copy from; to see it, `make run TESTS=1` and type `widgets` in a terminal.

| Widget | What it does |
| --- | --- |
| Label | Text; over several lines if it is at least two lines high |
| Button | Pressed with the mouse, Enter or Space |
| Switch | On or off, at once: for a setting |
| Card | A row for a setting: an icon, a name, a note, and room at the right for another widget; one that `opens` is pressed like a button |
| Text box | One line; `secret` shows stars, and a `label` shows while it is empty |
| Text area | Many lines, up to 4 MiB; `read_only` for text that is only shown |
| List | Lines to choose from; a double click or Enter opens one |
| Icons | Files or places, as a grid, as rows with notes, or as a sidebar; several can be chosen |
| Drawing | What the program draws itself; it gets the wheel and the mouse there |
| Drop-down | One of a few or many lines; it drops down for a click, Enter or Space |
| Tabs | Pages: `ui_page` puts a widget on one, and it is hidden on the others |
| Check box, radio buttons | On or off; one of a `group` |
| Slider, progress bar | A `value` from `min` to `max` |
| Menu bar | Drop-down menus |

- **Keys:** Tab and Shift+Tab move between widgets, the arrows and Space change
  the one that has the keys. A letter chooses the next line of a drop-down that
  begins with it. Ctrl+Tab and Ctrl+Shift+Tab go to another page from anywhere.
- **Text:** Shift with the arrows, Home or End selects, and so does dragging;
  a double click selects a word. Ctrl+C, Ctrl+X, Ctrl+V and Ctrl+A copy, cut,
  paste and select all. Ctrl with the left and right arrows moves by words.
- **Undo:** Ctrl+Z takes a change back, and Ctrl+Y or Ctrl+Shift+Z makes it again,
  in every text box and area. A word that was typed is one step, and so is text
  that was dragged. Each text remembers its last 1000 changes, up to 16 MiB
  (`user/lib/ui/undo.c`); `ui_text_set` starts again with none, `ui_text_replace`
  is a change like the user's, and `ui_text_undo` is for a menu. Nothing is
  remembered of a password.
- **The wheel** scrolls the list or text under the pointer. Scroll bars can be
  dragged.
- **Dragging:** selected text moves within its box and is copied to any other;
  Ctrl copies within one too. A `draggable` list or drawing gives `UI_DRAGGED`, and a
  widget gives `UI_DROPPED` for the kinds in its `drops`.
- **Your loop:** `ui_wait` says what happened (clicked, entered, changed,
  selected, opened, menu item, dragged, dropped, right-clicked, pasted, resized, closed).
- **Menus** can also open at the pointer (`ui_popup`) or under a button (`ui_popup_under`). The arrows, Enter and
  Esc work in every menu. A `roomy` one (`struct ui_menu` in `ui.h`) can have icons, ticks, the keys that do the same,
  lines between items, a strip of icons at the top, and menus beside its items: Files has one.

### Dialogs

`user/lib/ui/dialog.h` has ready-made ones. Each call returns when its dialog is
closed:

- `dialog_message`, `dialog_confirm` and `dialog_ask`: something to know, "are
  you sure", and a question with up to four buttons.
- `dialog_input`: a line of text.
- `dialog_open_file` and `dialog_save_file`: walk through directories and
  choose a file. Saving asks before it replaces one.

A dialog's window belongs to the one that opened it (`window_dialog`). The
server puts it in the middle of that window, keeps it on top, minimises both
together, and gives the window behind no keys and no mouse until the dialog
closes. Only a program itself can put a dialog on its window.

## The clipboard

`clipboard_copy`, and `clipboard_ask` followed by `EVENT_PASTE` and
`clipboard_take`, for text up to 1 MiB. The toolkit and the terminal do this for you.

- **The display server keeps the text**, so it is still there when the
  program that copied it has ended. It is gone after logging out.
- **Files that were cut** (`clipboard_cut`) are paths too, but whoever pastes them is told to move them.
- **Only the window with the keys** (or the wallpaper, when it has them) may copy or paste, so a program in the
  background cannot read what you copy.
- **Nobody can change it afterwards:** the server makes its own copy, and
  programs that paste get it for reading only.

## Drag and drop

A program calls `drag_start` while the mouse button is held in its window, with
text (`DRAG_TEXT`) or the names of files (`DRAG_FILES`). The pointer then
carries a label, which turns blue over a window that would take it. Letting go
drops it there and brings that window to the front. Esc ends the drag.

- **What the others see:** the window under the pointer is told only the kind
  and the place (`EVENT_DRAG`). It gets the data if the user lets go there
  (`EVENT_DROP`, `drag_take`), and nobody else ever does.
- **Only from a real press:** a program cannot start a drag unless the user is
  holding the button in its window.
- **Nobody waits:** a window answers with `drag_accept`, but one that is slow or
  hangs does not hold up the pointer. Only a "no" about the last place stops a
  drop; without an answer it is delivered.
- **The program that started it** always hears how it ended (`EVENT_DRAG_END`).

A tab of Files (`DRAG_TAB`) goes to another window of Files, and only if that said yes: the first one closes it then.
Files and the icons on the wallpaper offer files. The terminal, Files, Applications and others take them.

## Tests

- **`run wintest` (self-test):** maps a window's pixels, updates parts of
  them, checks focus events, that `window_draw` lands in the same pages,
  and that resizing keeps what fits and leaves old mappings valid. Then it
  misbehaves in every way it can, and checks that the desktop goes on.
  It also checks the clipboard, and what dialogs do to their windows.
- **`run winstress [SECONDS [SEED]]` (self-test):** programs that open, resize, draw and
  close as fast as they can, are killed in the middle, or send nonsense, all at once.
  The desktop must answer all the time, refuse what is not allowed, give back windows and
  memory, and still be the same process.
- **`run apitest` (self-test):** acts as a program built for version 1 of the
  display protocol ([gui-api.md](gui-api.md)).
- **`run ptytest` (self-test):** pseudo-terminals, and `/bin/sh` editing lines
  on one.
- **`run texttest` (self-test):** UTF-8, the smooth font, 60 damaged font files,
  and themes.
- **The self-test also:**
  - resizes, minimises, restores, moves and raises windows with the
    `windows` command, including a program that accepts `EVENT_RESIZE`;
  - checks `gfx stats`.
- **`tests/hwtest.py`, boot:** the splash, the login screen, logging in, the
  launcher with the mouse, the arrows and the search, the dock, and Shut down.
- **`tests/hwtest.py`, windows:** drives the desktop with QEMU's absolute pointer
  and keys, and checks the screen with `screendump`:
  - a toolkit window's pixels reach the screen;
  - typing into its text box and clicking its button reach the program;
  - dragging its corners and an edge resizes it;
  - the boxes light up, and a press on the close box can be taken back;
  - Backspace in a text box takes away a whole "ï";
  - the minimise box and the dock work.
- **`tests/hwtest.py`, terminal:** typing, history, Ctrl+C and Ctrl+D in the
  terminal, copy and paste, the wheel, resizing it and closing it.
- **`tests/hwtest.py`, widgets:** `/bin/widgets` with the mouse, the keys and the
  wheel: selecting, copying, saving through the dialogs.
- **`tests/hwtest.py`, windows arranged:** maximising, snapping, live resizing, the
  switcher and the other keys, and workspaces.
- **`tests/hwtest.py`, drag:** text within a text area, a line of a list, the
  terminal's text, a window that refuses, Esc, and a file dropped on a program and
  on the terminal.
- **`tests/hwtest.py`, icons:** open, choose, drag to and from a window, on a folder and
  on the trash, the menu, and hide them.
- **`tests/hwtest.py`, settings:** Settings and quick settings change the colours, the
  accent and the wallpaper, and save them; a notification pops up, or not while it is
  quiet; windows fade, or not.
- **`tests/hwtest.py`, people:** the search, the links to Network, Disks and
  Applications, a default app, another password after a wrong one, and a new person
  who logs in and is removed again.
