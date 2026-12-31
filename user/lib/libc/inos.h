/* inos's own calls and helpers: the parts of the C library that POSIX
   does not have. Windows, spawn, paging counters, and the step-51 socket
   calls (their POSIX shapes, with struct sockaddr, come next). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sys/types.h"
#include "inos/abi.h"
#include "inos/syscalls.h"        /* to read syscall_stats by number */

/* Read a line (without its '\n') from standard input into `line`.
   -1 at the end of input. (stdio.c) */
int64_t read_line(char *line, size_t size);

/* The old short names for the standard descriptors. */
#define STDIN  0
#define STDOUT 1
#define STDERR 2

/* ---- The machine ---- */
/* Mount disk `source` ("vda1", or "tmpfs") at `path`, or take what is there
   away. `type` is "ext2" or "fat32", or NULL for whatever it holds. Root
   only. 0, or -1: EBUSY while it is in use, ENODEV for no such disk, EINVAL if
   it holds no file system that inos knows. */
int mount(const char *source, const char *path, const char *type);
/* The same, with MOUNT_WRITE: it may be changed, whoever's it is (EROFS if INOS
   cannot change that file system); or MOUNT_READ_ONLY (inos/abi.h). mount leaves
   disks that are not marked as INOS's own as they are (docs/storage.md). */
int mount_flags(const char *source, const char *path, const char *type, int flags);
int umount(const char *path);

/* Sectors of a disk, 512 bytes each, whatever is on it: at most DISK_SECTORS_MAX at
   once. How many, or -1: ENODEV, EINVAL if it has no such sectors, EIO; and to write
   EBUSY while it is mounted or open, EROFS. Root only. */
ssize_t disk_read(const char *disk, uint64_t sector, unsigned count, void *buffer);
ssize_t disk_write(const char *disk, uint64_t sector, unsigned count, const void *buffer);

/* Open or close an encrypted disk, of which the caller knows the key (struct disk_crypt,
   inos/abi.h). /bin/cryptdisk finds it from a passphrase. Root only. */
int disk_crypt(struct disk_crypt *request);

/* One ICMP echo to `ip` (10.0.2.2 is 0x0A000202): how long the answer took, in
   microseconds, or -1: ETIMEDOUT after `ms`, ENODEV without a network card,
   ENOTCONN without an address. `ttl` may be NULL. */
int64_t ping(uint32_t ip, uint64_t ms, uint32_t *ttl);
/* The same, for IPv4 and IPv6 (the port does not matter). */
int64_t ping_address(const struct net_address *to, uint64_t ms, uint32_t *ttl);
/* Ask the network for an address again (DHCP). Root only. */
int net_renew(void);
/* Use a fixed IPv4 address from now on, or DHCP. Root only. -1 with EINVAL
   if the address, netmask and gateway do not fit together. It is gone after
   a restart, unless /etc/network says the same. */
int net_configure(const struct net_setup *setup);

/* ---- Programs ---- */
/* Start the program `request->path` as a child (a bare name is looked for
   in /bin), with its standard files from ours. Returns its id; wait for
   it with waitpid. (inos/abi.h has the kernel's own form of the request.) */
struct spawn_request_user {
    const char *path;               /* "upper", or "/bin/upper", or "./prog" */
    const char *args;               /* the text after its name (or NULL)     */
    int fds[3];                     /* the child's stdin, stdout and stderr: */
                                    /* our file numbers, or -1 for our own   */
    int nice;                       /* its priority, -10 to 10               */
};
#define spawn_request spawn_request_user
int spawn(const struct spawn_request *request);
/* The easy case: run `path` with `args`, sharing our input and output. */
int spawn_simple(const char *path, const char *arguments);

/* Wait for child `id` (or any, for -1) with waitpid, and give its exit
   code as a shell shows it: 128 + the signal if one ended it (139 for a
   crash, 130 for Ctrl+C). Returns its id, or -1. */
int wait_code(int id, int *code);

/* The program's arguments after its name, joined by spaces, as one string
   (the way inos programs read them before argv). */
int64_t args(char *buffer, uint64_t size);

/* Give up rights for good (DENY_ bits, inos/abi.h), for this program and all
   that it starts: now, or with DENY_AT_EXEC for what it runs next. deny(0, 0)
   only asks. Returns what the program has given up by now. */
int deny(int what, int flags);

/* Add the signed kernel module in the file `path` to the kernel, or take the one
   called `name` out (docs/modules.md). Root only. EKEYREJECTED: its signature
   is missing or wrong; ENOEXEC: it was built for another kernel. */
int module_load(const char *path);
int module_unload(const char *name);

/* Milliseconds since the machine started. */
uint64_t uptime(void);
/* The same as a signed number, for "how long until" and "how long ago". */
static inline int64_t now_ms(void) { return (int64_t)uptime(); }

/* Set this program's priority: -10 runs first, 0 is normal, 10 runs last. */
int nice(int value);

/* Grow the heap to `pages` pages from its start, the old SYS_MEMORY way
   (on brk). Returns the heap's start, or (void *)-1. */
void *memory(uint64_t pages);

/* The version of the system calls that this kernel has: major << 16 | minor, or
   0 if it does not say. INOS_ABI_VERSION is the one we were built for
   (docs/abi.md). */
unsigned abi_version(void);

/* This program's paging counters (struct vm_stats in inos/abi.h). */
int vmstat(struct vm_stats *out);

/* How often each system call has run, in all programs: fills `count`
   entries (SYS_COUNT at most). Returns how many. */
int syscall_stats(struct syscall_stat *out, int count);

/* ---- Windows ----
   A window's number is a descriptor: its channel to the display server
   (docs/gui.md). window_open fails if there is no desktop. poll says
   when an event is waiting. */
struct window_event;
#define WINDOW_RESIZABLE 1          /* window_create: its edges and corners can be dragged */
#define WINDOW_BEHIND    2          /* open below the other windows, without taking the keys */
#define WINDOW_DIALOG    4          /* window_dialog sets it */
int window_open(int width, int height, const char *title);
int window_create(int width, int height, const char *title, int flags);
/* The same with the frame's top left corner at (x, y), if it fits there. */
int window_create_at(int x, int y, int width, int height, const char *title, int flags);
/* A window that belongs to another of ours, `owner`: it opens in the middle
   of that, stays above it, and has no place of its own in the dock.
   Until it closes, the owner gets no keys and no mouse. One at a time. */
int window_dialog(int owner, int width, int height, const char *title, int flags);
int window_draw(int window, const uint32_t *pixels);
/* 1: an event came within `ms` milliseconds; 0: none. */
int window_event(int window, struct window_event *e, uint64_t ms);
/* The window's pixels, mapped into our memory: width x height of
   0x00RRGGBB, row after row. Draw there, then window_update the part that
   changed. NULL on error. After window_resize, unmap them
   (window_unmap) and map them again. */
uint32_t *window_map(int window, int width, int height);
void window_unmap(uint32_t *pixels, int width, int height);
int window_update(int window, int x, int y, int width, int height);
int window_resize(int window, int width, int height);
int window_title(int window, const char *title);        /* a new one */
/* The icon in the title bar and in the dock, by its name in /icons. A
   window starts with the one that has its program's name. */
int window_icon(int window, const char *name);
/* For moving pictures: ask for one EVENT_FRAME, which comes when the desktop
   has drawn and it is time for the next picture. That is up to 60 times a
   second, and once a second while the window is hidden. */
int window_frame(int window);
/* Tell the user something, also without a window: it shows for a moment, and
   quick settings keep it. `title` has room for 31 bytes, `text` for 71;
   `icon` is a name in /icons. For an app that does without some permission, the
   desktop shows the app's own name and icon, and keeps its newest few only.
   0, or -1: there is no desktop. */
int notify(const char *title, const char *text, const char *icon);
/* close() closes a window too, but keeps its pixels mapped until another
   window opens. */
int window_close(int window);

/* The clipboard: text, UTF-8, up to 1 MiB. Only the window with the keys
   may use it. Pasting takes two steps: clipboard_ask, and once EVENT_PASTE
   comes, clipboard_take gives the text (free it; "" if there is none). It
   ends with a '\0', but `length` (which may be NULL) counts any inside. */
int clipboard_copy(int window, const char *text, size_t length);
int clipboard_ask(int window);
char *clipboard_take(int window, size_t *length);
/* The same as clipboard_copy for files that are cut, not copied: a path on each line,
   each ending with '\n'. Pasting them moves them: EVENT_PASTE has `key` 1 then. */
int clipboard_cut(int window, const char *paths, size_t length);

/* Drag and drop. While the mouse button that went down in our window is
   still held, drag_start hands the desktop what the pointer now carries,
   with a few words to show beside it. The window gets no more of that press;
   EVENT_DRAG_END says how it ended, always. The window under the pointer,
   ours or another program's, gets EVENT_DRAG for each movement, and answers
   with drag_accept; it sees only the kind until the user lets go there. Then
   EVENT_DROP comes, and drag_take gives the data (free it), as
   clipboard_take does. */
#define DRAG_TEXT  1                /* UTF-8, up to 1 MiB */
#define DRAG_FILES 2                /* absolute paths, each ending with '\n' */
#define DRAG_TAB   4                /* a tab of Files, for another window of Files. Only a
                                       window that said yes to it gets it */
int drag_start(int window, int kind, const char *data, size_t length, const char *label);
int drag_accept(int window, bool yes);
char *drag_take(int window, size_t *length);

/* ---- The display: for a display server (docs/gui.md) ----
   Take the whole screen, the keyboard and the mouse (root only; EBUSY
   while the desktop or another program has them). Then: map the picture
   and draw in it, display_present what changed, and read (or poll) the
   descriptor for struct input_event. Closing it brings the console back. */
int display_open(struct display_info *info);
int display_info(int display, struct display_info *info);   /* the same, for a display we were given */
uint32_t *display_map(int display, const struct display_info *info);
int display_present(int display, int x, int y, int width, int height);
/* Several parts at once: a whole frame, which shows in one piece if there is a
   graphics card. At most DISPLAY_SHOW_MAX. */
int display_show(int display, const struct display_rect *parts, int count);
/* Have the graphics card draw (struct display_draw), at most DISPLAY_DRAW_MAX at once.
   ENOTSUP: there is no card that can. Then draw in the display's picture. EIO: it failed
   just now, and what was on the screen is lost. */
int display_draw(int display, const struct display_draw *commands, int count);
int display_cursor(int display, int x, int y, bool visible);

/* ---- Channels: messages between programs on this machine ----
   A server listens on a name such as "/display"; a client connects to it.
   Messages arrive whole and in order. One can carry an open file: `fd` to
   send one, or -1; on receiving, *fd is a new descriptor, or -1.
   channel_receive gives the length, or 0 once the other end is closed.
   poll works on both kinds of descriptor, and fcntl's O_NONBLOCK. */
int channel_listen(const char *name);
int channel_connect(const char *name);
int channel_connect_wait(const char *name);     /* tries for a second while too many wait (EAGAIN) */
int channel_accept(int listener);
ssize_t channel_send(int channel, const void *data, size_t length, int fd);
ssize_t channel_receive(int channel, void *buffer, size_t size, int *fd);
int channel_peer(int channel, struct channel_peer *peer);
/* For a server: the folder ("/apps/calculator") of the app that connected, or "" if
   it was no app. The length, or -1 (ERANGE: `size` is too small; 128 always do). */
int channel_app(int channel, char *folder, size_t size);

/* ---- Sockets (step 51), still in their first shapes ----
   With O_NONBLOCK (fcntl), calls that would wait fail with EAGAIN, and
   connect with EINPROGRESS: poll says POLLOUT when it is done, and SO_ERROR
   how it went. docs/network.md has the details. */
int socket(int type);                         /* SOCKET_TCP or SOCKET_UDP */
int bind(int s, uint16_t port);
int listen(int s);
int accept(int s, struct net_address *from);
int connect(int s, const struct net_address *to);
ssize_t sendto(int s, const void *data, size_t length, const struct net_address *to);
ssize_t recvfrom(int s, void *buffer, size_t size, struct net_address *from);
int timeout(int s, uint64_t ms);              /* reads give up after ms (0: never) */
int setsockopt(int s, int level, int option, const void *value, uint32_t size);
int getsockopt(int s, int level, int option, void *value, uint32_t *size);
int shutdown(int s, int how);                 /* SHUT_WR: we send no more, but still read */
int getsockname(int s, struct net_address *ours);
int getpeername(int s, struct net_address *theirs);

/* ---- Small helpers ---- */
/* `text` without the white space around it: a place in it, and its end moved. */
char *text_trim(char *text);
/* Is a directory there (or a link to one)? */
bool is_directory(const char *path);

/* ---- Printing without printf ---- */
void print(const char *text);
void print_error(const char *text);
void print_number(uint64_t value);
void print_hex(uint64_t value);

/* The old name for write. */
ssize_t write_file(int fd, const void *data, size_t count);
