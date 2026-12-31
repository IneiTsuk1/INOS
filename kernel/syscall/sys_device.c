/* System calls for devices: the display with its keyboard and mouse, which
   devices there are, and terminals (ioctl, openpty). Sound is in sys_audio.c. A program reads and writes most others as files
   in /dev (devfs.c). */
#include "syscall_internal.h"
#include "open_file.h"
#include "caps.h"
#include "console.h"
#include "devices.h"
#include "display.h"
#include "heap.h"
#include "pty.h"
#include "string.h"
#include "thread.h"

/* ---- The display ------------------------------------------------------------- */

/* display_open(info): take the screen, keyboard and mouse. Needs CAP_DISPLAY:
   whoever has them sees every key and covers the whole screen. mmap the
   descriptor (MAP_SHARED) to draw, read it for input, close it to give
   them back. */
int64_t sys_display_open(struct interrupt_frame *f) {
    if (!caps_have(CAP_DISPLAY)) return -EPERM;
    struct display_info info;
    struct open_file *file = new_file(FILE_DISPLAY, O_RDWR);
    if (file == NULL) return -ENOMEM;
    int64_t error = display_open(&info);
    if (error) {
        kfree(file);
        return error;
    }
    int64_t fd = copy_to_user(ARG1, &info, sizeof(info)) ? install_file(file, true) : -EFAULT;
    if (fd < 0) free_file(file);
    return fd;
}

static bool is_display(uint64_t fd) {
    struct open_file *file = get_file(fd);
    return file != NULL && file->kind == FILE_DISPLAY;
}

/* Coordinates from a program, cut to a range in which adding two of them
   cannot overflow an int. */
static int small(uint64_t value) {
    int64_t v = (int64_t)value;
    return v < -100000 ? -100000 : v > 100000 ? 100000 : (int)v;
}

/* display_info(display, info): its size. The desktop gets its display from
   the session manager, which took it with display_open. */
int64_t sys_display_info(struct interrupt_frame *f) {
    struct display_info info;
    if (!is_display(ARG1)) return -EBADF;
    display_describe(&info);
    return copy_to_user(ARG2, &info, sizeof(info)) ? 0 : -EFAULT;
}

int64_t sys_display_present(struct interrupt_frame *f) {
    if (!is_display(ARG1)) return -EBADF;
    display_present(small(ARG2), small(ARG3), small(ARG4), small(ARG5));
    return 0;
}

/* display_show(display, rects, count): a whole frame at once. */
int64_t sys_display_show(struct interrupt_frame *f) {
    struct display_rect parts[DISPLAY_SHOW_MAX];
    if (!is_display(ARG1)) return -EBADF;
    if (ARG3 < 1 || ARG3 > DISPLAY_SHOW_MAX) return -EINVAL;
    if (!copy_from_user(parts, ARG2, ARG3 * sizeof(parts[0]))) return -EFAULT;
    int count = (int)ARG3;
    for (int i = 0; i < count; i++) {
        parts[i] = (struct display_rect){ small((uint64_t)(int64_t)parts[i].x), small((uint64_t)(int64_t)parts[i].y),
                                          small((uint64_t)(int64_t)parts[i].width), small((uint64_t)(int64_t)parts[i].height) };
    }
    display_show(parts, count);
    return 0;
}

/* display_draw(display, commands, count): the graphics card draws. */
int64_t sys_display_draw(struct interrupt_frame *f) {
    if (!is_display(ARG1)) return -EBADF;
    if (ARG3 < 1 || ARG3 > DISPLAY_DRAW_MAX) return -EINVAL;
    uint64_t bytes = ARG3 * sizeof(struct display_draw);
    struct display_draw *commands = kmalloc(bytes);
    if (commands == NULL) return -ENOMEM;
    int64_t result = copy_from_user(commands, ARG2, bytes) ? display_draw(commands, (int)ARG3) : -EFAULT;
    kfree(commands);
    return result;
}

int64_t sys_display_cursor(struct interrupt_frame *f) {
    if (!is_display(ARG1)) return -EBADF;
    display_cursor(small(ARG2), small(ARG3), ARG4 != 0);
    return 0;
}

int64_t read_input_events(struct open_file *file, uint64_t buffer, uint64_t length) {
    struct input_event events[16];
    uint64_t count = length / sizeof(events[0]);
    if (count == 0) return -EINVAL;
    if (count > 16) count = 16;
    if (!user_buffer_ok(buffer, count * sizeof(events[0]), true)) return -EFAULT;
    int64_t n = display_read(events, (int)count, file->flags & O_NONBLOCK);
    if (n <= 0) return n;
    return copy_to_user(buffer, events, (uint64_t)n * sizeof(events[0])) ? n * (int64_t)sizeof(events[0]) : -EFAULT;
}

/* ---- Which devices there are ------------------------------------------------- */

/* device_watch(): a descriptor that can be read (and poll says so) each time the
   list in /proc/devices has changed since the last read. */
int64_t sys_device_watch(struct interrupt_frame *f) {
    (void)f;
    struct open_file *file = new_file(FILE_DEVICES, O_RDONLY);
    if (file == NULL) return -ENOMEM;
    file->offset = devices_generation();
    int64_t fd = install_file(file, true);
    if (fd < 0) free_file(file);
    return fd;
}

/* Gives the number of the newest change, as a uint64_t. */
int64_t device_watch_read(struct open_file *file, uint64_t buffer, uint64_t length) {
    uint64_t now;
    if (length < sizeof(now)) return -EINVAL;
    if (!user_buffer_ok(buffer, sizeof(now), true)) return -EFAULT;
    int64_t error = devices_wait(file->offset, file->flags & O_NONBLOCK);
    if (error) return error;
    now = devices_generation();
    if (!copy_to_user(buffer, &now, sizeof(now))) return -EFAULT;
    file->offset = now;
    return sizeof(now);
}

/* ---- Terminals --------------------------------------------------------------- */

/* openpty(fds): a new pseudo-terminal: fds[0] is its master, for whoever
   shows it, and fds[1] its slave, for the programs that run on it. */
int64_t sys_openpty(struct interrupt_frame *f) {
    struct pty *p = pty_create();
    struct open_file *master = new_file(FILE_PTY_MASTER, O_RDWR), *slave = new_file(FILE_PTY_SLAVE, O_RDWR);
    if (p == NULL || master == NULL || slave == NULL) {
        kfree(master);
        kfree(slave);
        kfree(p);                               /* nobody else has seen it */
        return -ENOMEM;
    }
    master->pty = slave->pty = p;
    return install_pair(ARG1, master, slave, false);
}

/* The same for a pseudo-terminal, from either end. */
static int64_t pty_ioctl(struct pty *pty, bool master, uint64_t request, uint64_t arg) {
    struct thread *p = process_current();
    struct termios t;
    struct winsize size;
    int group;
    int64_t error;
    switch (request) {
    case TCGETS:
        pty_get_settings(pty, &t);
        return copy_to_user(arg, &t, sizeof(t)) ? 0 : -EFAULT;
    case TCSETS: case TCSETSW: case TCSETSF:
        if (!copy_from_user(&t, arg, sizeof(t))) return -EFAULT;
        if (!master && (error = pty_may_use(pty, PTY_CHANGE))) return error;
        pty_set_settings(pty, &t, request == TCSETSF);
        return 0;
    case TIOCGWINSZ:
        pty_get_size(pty, &size);
        return copy_to_user(arg, &size, sizeof(size)) ? 0 : -EFAULT;
    case TIOCSWINSZ:
        if (!copy_from_user(&size, arg, sizeof(size))) return -EFAULT;
        pty_set_size(pty, &size);
        return 0;
    case TIOCSCTTY:
        if (p->sid != p->id) return -EPERM;     /* only a session's leader, after setsid */
        pty_take(pty, p->sid, p->group);
        return 0;
    case TIOCGPGRP:
        if ((group = pty_group(pty)) == 0) return -ENOTTY;      /* no session has it */
        return copy_to_user(arg, &group, sizeof(group)) ? 0 : -EFAULT;
    case TIOCSPGRP:
        if (!copy_from_user(&group, arg, sizeof(group))) return -EFAULT;
        if (group <= 0) return -EINVAL;
        if (!master && (error = pty_may_use(pty, PTY_CHANGE))) return error;
        return pty_set_group(pty, p->sid, group);
    default:
        return -ENOTTY;
    }
}

/* ioctl(fd, request, arg): a terminal's settings and size. The text
   console's lines are always edited by the kernel: tcsetattr can only stop
   it showing them (for a password). */
int64_t sys_ioctl(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (is_pty(file)) return pty_ioctl(file->pty, file->kind == FILE_PTY_MASTER, ARG2, ARG3);
    if (file->kind != FILE_INPUT && file->kind != FILE_OUTPUT && file->kind != FILE_ERRORS) return -ENOTTY;
    struct thread *p = process_current();
    struct termios t;
    struct winsize size;
    switch (ARG2) {
    case TCGETS:
        memset(&t, 0, sizeof(t));
        t.c_lflag = ISIG | ICANON | ECHOE | ECHOK | (p->keyboard_no_echo ? 0 : ECHO);
        return copy_to_user(ARG3, &t, sizeof(t)) ? 0 : -EFAULT;
    case TCSETS: case TCSETSW: case TCSETSF:
        if (!copy_from_user(&t, ARG3, sizeof(t))) return -EFAULT;
        p->keyboard_no_echo = !(t.c_lflag & ECHO);
        return 0;
    case TIOCGWINSZ:
        size = (struct winsize){ .ws_row = (uint16_t)console_rows(), .ws_col = (uint16_t)console_columns() };
        return copy_to_user(ARG3, &size, sizeof(size)) ? 0 : -EFAULT;
    default:
        return -ENOTTY;
    }
}
