# Applications

An application ("app") is a folder with everything it needs, and a manifest
that says what it is and what it may do:

```
/apps/filemanager/manifest
                 /app.elf
                 /icon.bmp
/apps/texteditor/...
```

Apps in `/apps` are everyone's, and only root can change them. Each user can
have more in `.apps` in their home directory. The launcher shows all of them,
Files finds the right one for a file, and `app` installs and removes them.

## The manifest

Lines of `key = value`; those that start with `#` are comments.

```
id = org.inos.texteditor
name = Text Editor
version = 1.0
about = Write and change text files
program = app.elf
icon = icon.bmp
permissions = files
opens = text .txt .md .c .h
```

| Key | What |
| --- | --- |
| `id` | Which app this is, wherever it is installed: no two have the same one. Letters, digits, `.`, `-` and `_`, with at least one dot |
| `name` | What people see (up to 23 characters) |
| `version` | Any text (up to 15 characters) |
| `program` | The program, in the folder. Only apps in `/apps` may name one elsewhere, with its whole path, as the terminal and Settings do; those cannot be packed |
| `about` | One line. May be left out, as may all that follow |
| `icon` | A BMP with alpha, 96 x 96: it is made smaller for each place. Without it, the one in `/icons` with the app's short name |
| `permissions` | What it may do, see below. None: nothing special |
| `needs` | Other apps that must be there, and their lowest version: `org.inos.base 1.2, inos 1.1` ([packages.md](packages.md#what-an-app-needs)) |
| `opens` | File endings, `text` for any other file that is text, `folder` for folders |

`id`, `name`, `version` and `program` must be there. A key that the system does not
know is left alone; a permission it does not know means that the app is not
installed. The folder's name is the app's *short name* (letters, digits, `-` and `_`,
up to 23), which `app run`, `/etc/dock` and `ps` use.

## Permissions

An app may never do more than the user who starts it. It also has to ask for these:

| Permission | Without it |
| --- | --- |
| `files-read` | Only files that everyone may read |
| `files` | The same, and it changes only what everyone may change |
| `network` | No sockets |
| `sound` | It cannot play: no streams of sound, no `/dev/audio`, and it cannot change `/dev/volume` |
| `microphone` | It cannot record |
| `programs` | It cannot start other programs |
| `processes` | No signals to, and no priorities for, programs other than itself and its children |
| `all` | Everything the user may do; the desktop's windows too. For root also its [capabilities](security.md#capabilities) for the machine |

**How it works.** The kernel enforces this, not the app, the library or the launcher.
Whenever a program in an app's folder starts, the kernel reads the manifest there and takes the rest away
(`kernel/security/manifest.c`). It makes no difference who starts it, or whether by its path, through a link, or with `app run`.
If the manifest is missing or longer than 4096 bytes, the program has no permissions.
`deny(what, flags)` (system call 212) gives rights up for good: for the program, and for all
that it starts. `app run` calls it too, with `DENY_AT_EXEC`, for apps whose program is elsewhere. Set-user-id programs give no new rights to a program that
gave some up. `init` and the desktop see on the channel (`channel_peer`) what a program gave up,
and take no requests to manage windows or services from it: otherwise an app could have
the desktop start a program for it. The checks are in `kernel/security/perm.c`.

**What it does not do.**

- Files that everyone may read stay readable without `files-read`, and most files are
  made that way (0644). Keep what is private at 0600.
- `files` is a lot of trust: an app that can write in your home directory can write
  `.startup` there, whose programs run without limits at the next login.
- `microphone` limits apps only. An app that asks for `all` has it.
- Without `files-read` an app cannot read your settings if your home is closed to others,
  as root's is (0700). It then has the colours in `/etc/theme`.
- There is no question at the first use: the manifest is shown when you install the app.
- A program outside an app's folder has no limits: neither one in `/bin`, nor a copy that you make of an app's
  program. An app whose manifest names a program elsewhere has them only from `app run`.
- An app sees the clipboard only while its window has the keys, as any program does.

## `app`

| Command | What it does |
| --- | --- |
| `app list` | What is installed |
| `app info NAME`, or a package or folder | What it is, and what it may do |
| `app run NAME [ARGUMENTS]` | Start it |
| `app open FILE` | Start the app for this file |
| `app available` | What the catalogues have |
| `app install NAME`, or a package or folder | Install or update, with what it needs: as root in `/apps`, as anyone else in `~/.apps`. `--unsigned` before it: also what nobody signed |
| `app upgrade [NAME]` | Update everything that the catalogues have a newer version of, or only this |
| `app remove NAME` | Remove it |
| `app pack FOLDER PACKAGE` | Make a package |

A package (`NAME.app`) is a tar archive (ustar) with one folder, so
`tar --format=ustar -cf NAME.app NAME` on another machine makes one too. A double click in Files
installs one, after showing what it may do and who signed it.

Any number of apps is installed, updated or removed as one change: all of it happens or nothing, also if the power fails.
An app that runs meanwhile goes on with its old files. A package is refused if a file would go outside its folder, if another app has the
name or the id, or if it was changed after it was signed. [packages.md](packages.md) is about all of this: signatures, catalogues, what apps need, and upgrades.

The catalogue `/packages` came with the system.

## Making an app

1. Make `user/apps/NAME/` with a `manifest`, a `main.c` and any other `.c` and `.h` files.
   `make` builds them into `/apps/NAME/app.elf` on the root disk.
2. Add its icon to `APP_ICONS` in `tools/make_icons.py`. Without one it gets the icon for programs.
   In `user/packages/NAME/` instead, it becomes the signed package `/packages/NAME.app` in the catalogue. The short name must be new.
3. For a line in the dock, add its short name to `root/etc/dock`.

[app-api.md](app-api.md) is about sound, notifications, files, devices, settings and more, and
[gui-api.md](gui-api.md) about windows and widgets. `user/lib/system/apps.h` finds apps and
reads manifests, and `user/lib/system/files.h` copies, moves and deletes whole folders.

## Files

`user/apps/filemanager`, laid out as the File Explorer of Windows 11. From the top: tabs; back, forward, up,
refresh, the address and a search; a bar with New, Cut, Copy, Paste, Rename, Delete, Sort and View. At the left are
the places of the user, the trash, and the disks.

- **Address:** a click on a name goes there. A click beside the names, or Ctrl+L, makes it text to type in.
- **Search:** what has these letters in its name, here and in the folders below. It stops after 1.5 seconds, at
  12 folders deep or at 5000 items, and says when there is more. It does not follow links, or go into `/proc` and `/dev`.
- **View:** columns or large icons. A click on a column's title sorts by it, and a second one the other way.
  "Details" shows what is chosen at the right, with a picture if it is one of at most 4 MB. The view, that pane and
  hidden files are remembered (`app_setting_set`).
- **Mouse:** a double click opens. Drag to another folder, a place or another window to move; with Ctrl, to copy.
- **The right button** has a menu for what is chosen (Cut, Copy, Rename, Delete, Open, Open with, Copy as path,
  Properties), one for the folder (View, Sort by, Refresh, Paste, New, a terminal here), and one for a place at the left.
- **Keys:** arrows and Enter; Ctrl+C, X and V; Ctrl+Shift+C copies the path; Ctrl+R renames; Ctrl+N makes a folder;
  Ctrl+F searches; Alt+Enter shows the properties; Delete puts in the trash, with Shift it deletes at once; Backspace
  or Alt+Up goes up; Alt+Left and Right go back and forward.
- **Tabs:** Ctrl+T, Ctrl+W, Ctrl+Tab and Ctrl+Shift+Tab; at most 12.
- **Trash:** `~/.trash`. Something on another disk cannot go there: it asks whether to delete it for good.
- Copying runs in a thread of its own, with a window that can stop it.

It has the permission `all`, because what it starts would otherwise have its limits too.

### Which app opens what

Without a choice it is the first app, by title, whose manifest names the file's ending, and then
the first that opens `text`. The user's choice comes before that: in Settings, Apps, Default apps, or in
Files with Open with, and then "always". Installing an app never changes a choice. They are in
`~/.defaults`, and for everyone in `/etc/defaults`:

```
.html = texteditor
text = texteditor
folder = filemanager
```

`text` is for text whose ending no app names. If the chosen app is not there any more, or
does not open such a file, it is as if there was no choice. `apps_for_file` in `user/lib/system/apps.h` answers for every program.

## Applications

`user/apps/appmanager`: what is installed, what the catalogues have, and what is newer there; what each app may do, and buttons to open,
install, update and remove. Updating everyone's apps takes root's password. "Install a file" takes a package from anywhere, and so does dropping one on the list. It uses
`/bin/app` for the work, so the same rules hold: guest installs for itself, and cannot remove what is everyone's.
Terminal and Settings are parts of the system and stay. It has the permission `all` for the same reason as Files.

## Text Editor

`user/apps/texteditor`: files up to 4 MiB. Ctrl+N, O, S, Shift+S and Q; Ctrl+Z and Ctrl+Y undo and
redo; Ctrl+F finds and replaces, in small letters or capitals. It asks before a changed text goes, and before it
writes over a file that another program changed.

## Image Viewer

`user/apps/imageviewer`: .bmp and .png pictures. The arrows (or Page Up and Down) show the others in the folder; the wheel, + and -
zoom; 0 fits it in the window, 1 is a pixel for a pixel; drag to move it; R turns what is shown, not the file.

## Calculator

`user/apps/calculator`: type a sum, or use the buttons. It knows `+ - * / ^ % !`, brackets, `pi`, `e`, `ans` (the
answer before), and `sqrt sin cos tan asin acos atan exp ln log abs`, in radians or degrees. A double click in the
list takes an answer from there. It asks for no permission. `app run calculator 2*3` prints the answer, without a window.

## System Monitor

`user/apps/systemmonitor`: what runs, and how busy the machine is. It is laid out as the Task Manager of Windows 11: the pages
at the left (the button above them leaves only their icons), a search at the top, and at the right of a page's title what can be done.

| Page | What it has |
| --- | --- |
| Processes | The apps, the other programs and the kernel's threads, each kind under a title that opens and closes. The more of the processor or the memory one takes, the darker its cell |
| Performance | A card for the processors, the memory, each disk and the network, and a large graph of the last two minutes with the facts of the chosen one. "Each processor" gives every one its own graph, with the threads that wait for it and how often it switches |
| Users | What each user's programs take together. The arrow shows them |
| Details | Every program and kernel thread by its real name, with its number, state, user, time and threads |
| Services | What init looks after |
| Messages | The newest warnings and errors of the [system log](logging.md) |

- A click on a column's head sorts by it, and another click turns that round.
- The search (Ctrl+F) looks for a name, a user or a number, on every page with a table. Escape ends it.
- Ctrl+Tab goes to the next page. Left and Right close and open a row that has others under it.
- "End task", or Delete, ends a program after a question; guest can only end its own. The right button has "End at once", "What it said",
  which opens the Log Viewer, and "Go to details".
- Percentages are of all processors together, except on the graphs of "Each processor".

`table.c` is the table, `lists.c` what is in it, and `performance.c` the graphs.
It reads these through `machine.h`, and `/proc/memory` itself. They are made for programs:

- `stat`: `now` in microseconds, and lines `cpuN NAME VALUE` for each CPU ([architecture.md](architecture.md#seeing-what-the-scheduler-does)).
  `disk NAME READ WRITTEN` for each whole disk, in kB: what it really did, not what was in memory already. `net SENT RECEIVED`, in bytes, if there
  is a network card.
- `tasks`: a line for each thread: id, process (0: the kernel's), parent, user, state, CPU, nice, CPU time in microseconds, memory in
  kB, and the name.
- `memory`: `NAME VALUE` lines, in kB ([memory.md](memory.md#the-figures)).

It has the permissions `processes`, for ending programs, and `programs` and `files-read`, because the Log Viewer that it opens
gets no more rights than it has itself.

## Log Viewer

`user/apps/logviewer`: the [system log](logging.md), in a list that follows what is new while its end is in sight. The search box
looks in the text, the program and the topic; the drop-downs choose the level, the source (kernel, services or programs) and
whether to show what was kept from before this start. A click shows all of a message below the list. Ctrl+C copies it, and the menu
copies everything that is shown. `logviewer NUMBER` or `logviewer PROGRAM` shows only one process or program.
It may read files (`files-read`), and so what its user's programs said; the kernel decides what it sees.

## Web Browser

`user/apps/browser`: pages from `https://` and `http://` addresses, and `.html` files. It shows their text, links, lists and pictures
(PNG and BMP), in the desktop's colours.

- **Keys:** Ctrl+L goes to the address; Alt+Left and Right, or Backspace, go back and forward; Ctrl+R fetches the page
  again; Esc stops; Ctrl with +, - and 0 changes the size of the text; the arrows, Page Up and Down, Space, Home and End scroll.
- **https:** a page is only shown if the server proves who it is ([tls.md](tls.md)). An address without `http://` or `https://`
  is tried with `https` first.
- **Not yet:** style sheets, forms, JPEG and GIF pictures, and columns that
  line up in tables: the cells of a row stand one after the other.
- **Never:** a page's programs do not run, cookies are not kept or sent, and a server is told only `User-Agent: inos`. A page
  from the web cannot open files on this computer, also not when its server sends the browser on to one.
- It may use the network and read files (`network files-read`), and nothing else: the kernel stops it from writing files or starting programs,
  also if a page should find a mistake in it.

How it works: `fetch.c` gets an address in a thread of its own, `html.c` turns a page into a list of pieces (text with a
look, line ends, pictures), and `layout.c` puts those on lines for the window's width. `url.c` takes addresses apart. None of
the four trusts what it reads. A page may have 4 MiB, and its pictures 8 million pixels together.

## Disks

`user/apps/disks`: every disk and partition, how full it is and where it is mounted. Open shows one in Files; Mount and
Unmount ask for root's password (below), and are the way to take a USB stick out safely. A stick that is plugged in is mounted by itself, and shows here and in Files. The disk that INOS runs from cannot be
unmounted. Disks of other systems can only be read ([storage.md](storage.md#whose-disk-it-is)), until **Allow changes**, which asks first
and then wants root's password. An encrypted disk has **Unlock** in place of Mount: it asks for the passphrase, and
**Lock** closes it again. The app reads `/proc/volumes`, made for programs, and `statvfs`:

- `disk NAME PARENT KB rw|ro FAILED MODEL`: a disk or partition; the parent is `-` for a whole disk; how many transfers failed.
- `holds NAME TYPE inos|other`: which file system is on it (`luks`: it is encrypted), and whether it is marked as inos's.
- `opened NAME DISK`: an unlocked disk, and the encrypted one that it is in.
- `mount SOURCE TYPE USERS PATH`: what is mounted, and how many files are open there.

## Network

`user/apps/networkcheck`: the address, router and name server, and three things to do:

- **Check the network** goes from the card outwards (cable, address, router, names, a web server) and says in words what
  is wrong at the first step that fails. The last two steps ask for `example.com`.
- **Ping** asks a machine four times to answer; **Look up** finds a name's address.
- **New address** asks DHCP again, with root's password. Without an answer the old address stays.

A thread asks the questions, so the window never waits. It reads `/proc/net` and `/proc/netcard`.

## What only root may do, from a window

`user/lib/ui/admin.h`: `admin_run` asks for root's password in a dialog and gives it to `/bin/su`, which checks it and runs one
command. The app itself never becomes root. As root there is no question. It needs the permission `all`, because a
program that gave up rights gets none back from `su`. `admin_run_with` also gives the command its input (a new
password, say) and tells what it said; `admin_program` runs a program as the user in the same way.

## Mines

`user/packages/mines`, in the catalogue: a click opens a field, the right button puts a flag on it. Or the arrows, Space and F;
N starts again.

## Skylands

`user/packages/skylands`, in the catalogue: a 3D benchmark. A camera flies for a minute over floating islands, from an
afternoon to a night with northern lights, and at the end there is a score. The flight takes as long on every computer; a faster one
draws more frames on the way.

- **It measures the processor, not the graphics card.** Programs have no way yet to have the card draw in 3D
  ([graphics.md](graphics.md)), so the app has a renderer of its own, which uses every
  processor. For the desktop's own drawing, by the card or not, there is `windows bench` ([graphics.md](graphics.md#how-fast-is-it)).
- **The score** is ten times the frames a second, on average. Only compare scores with the same quality, size and number of
  processors: the result says them, and how it was the last time with the same ones. "Slowest 1%" is how fast the slowest hundredth
  of the frames were: far below the average means that it stutters.
- **Quality:** Low has no shadows. Medium has shadows, rough surfaces and northern lights. High has twice as fine shadows, more
  triangles and trees, and four samples in each pixel, for smooth edges; it takes about 100 MB.
- **Frames that are not shown count too.** The desktop shows at most 60 a second, so it gets the newest one whenever it is ready.
- **Keys:** Esc stops the flight, H hides the figures. Copy puts the result on the clipboard.
- **Without a window:** `app run skylands measure [QUALITY [WIDTHxHEIGHT [THREADS]]]` draws the same 30 frames each time, and says how long
  they took. `app run skylands check` compares what one thread and four draw.

How it works: `scene.c` has the islands and the camera, and `build.c` makes their shapes. `render.c` puts the triangles in lists, one
for each tile of 64 x 64 samples, and the threads take a tile at a time: first which triangle is in front, then the light (`shade.c`), once for
each sample that is seen. The shadows are a picture of the scene from where the sun is, drawn the same way. `render.h` does not say who draws,
so a renderer on the graphics card can take its place.

## Tests

- `run apptest` (self-test): each right that `deny` takes, manifests, and installing,
  updating and removing as guest, with broken and hostile packages; which app opens what; reading PNG pictures. `run apptest desktop`: what the desktop refuses an app.
- `tests/hwtest.py`, apps: Files and the Text Editor with the mouse and the keys, and an app installed while the
  desktop runs. Small apps: the calculator, the image viewer and the system monitor. Logs: the Log Viewer and System Monitor's page Messages. App manager: installing a
  game from the catalogue, playing it, and removing it. Skylands: measuring, and a flight. Disks and network: unmounting and mounting a USB stick with a
  wrong and the right password, the check, ping, and a new address. Browser: pages,
  pictures and links from a web server in the test itself.
- `run packagetest`, `make upgradecrashtest`: [packages.md](packages.md#tests).
- `run captest` (self-test): that an app has its limits however it is started.
- `make disktest`, its part `window`: Allow changes, Unlock and Lock in Disks.
- `run admintest` (self-test): the system calls behind Disks and Network, and who may use them.
