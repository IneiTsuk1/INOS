/* System calls on open files: read, write, lseek, close, dup, fcntl,
   ftruncate, poll, and standard input. What makes one is elsewhere: open in
   sys_fs.c, pipes, channels and Unix sockets in sys_ipc.c, sockets in
   sys_net.c. */
#include "syscall_internal.h"
#include "open_file.h"
#include "channel.h"
#include "devices.h"
#include "display.h"
#include "eventfd.h"
#include "heap.h"
#include "keyboard.h"
#include "line.h"
#include "lock.h"
#include "net.h"
#include "pipe.h"
#include "poll.h"
#include "print.h"
#include "pty.h"
#include "shm.h"
#include "socket.h"
#include "sound.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "tsc.h"
#include "unixsock.h"
#include "vfs.h"

/* ---- Standard input ---------------------------------------------------------- */

/* Lines typed for a program's standard input, and how far it has read. */
static char typed[LINE_MAX + 1];
static size_t typed_length, typed_offset;

/* Guards where every reader of standard input has got to: `typed`, and each
   process's input_offset. Several threads may read at once, and one that
   looked, and then took what another had taken, would read past the end. */
static struct lock input_lock;

/* The next bytes of data[0..size), from *offset on. */
static int64_t take_input(char *buffer, uint64_t length, const char *data, size_t size, size_t *offset) {
    uint64_t left = size - *offset;
    if (length > left) length = left;
    memcpy(buffer, data + *offset, length);
    *offset += length;
    return (int64_t)length;
}

/* Read standard input: from the pipe, or a line at a time from the
   keyboard, or nothing at all for a program running in the background. At
   most a line's worth: the lock is held for the copy. */
static int64_t read_input(char *buffer, uint64_t length) {
    struct thread *t = process_current();
    int64_t n;
    if (t->input) {
        lock_acquire(&input_lock);
        n = take_input(buffer, length, t->input, t->input_length, &t->input_offset);
        lock_release(&input_lock);
        return n;                                /* 0 at the end: end of file */
    }
    if (!t->keyboard_input || length == 0) return 0;
    lock_acquire(&input_lock);
    n = take_input(buffer, length, typed, typed_length, &typed_offset);
    lock_release(&input_lock);
    if (n > 0) return n;

    char line[LINE_MAX];                         /* nothing left: read a line */
    t->reading_keyboard = true;
    enum line_result result = t->keyboard_no_echo ? line_read_secret(line)
                                                  : line_read("", line, NULL);
    t->reading_keyboard = false;
    if (result == LINE_CANCELLED) exit_program_signal(SIGINT);   /* Ctrl+C */
    if (result == LINE_END) return 0;                             /* Ctrl+D */
    lock_acquire(&input_lock);
    typed_length = strlen(line);
    memcpy(typed, line, typed_length);
    typed[typed_length++] = '\n';
    typed_offset = 0;
    n = take_input(buffer, length, typed, typed_length, &typed_offset);
    lock_release(&input_lock);
    return n;
}

/* ---- read, write, close ------------------------------------------------------ */

int64_t sys_read(struct interrupt_frame *f) {
    uint64_t fd = ARG1, buffer = ARG2, length = ARG3;
    struct open_file *file = get_file(fd);
    if (file == NULL) return -EBADF;
    if (file->kind == FILE_SOCKET) return socket_read(file, buffer, length, 0);
    if (!can_read(file)) return -EBADF;
    if (file->kind == FILE_DIR) return -EISDIR;
    if (file->kind == FILE_SHM) return -EINVAL;             /* use mmap */
    if (file->kind == FILE_OUTPUT || file->kind == FILE_ERRORS) return -EBADF;
    if (file->kind == FILE_CHANNEL || file->kind == FILE_LISTENER) return -EINVAL;   /* channel_receive */
    if (file->kind == FILE_DISPLAY) return read_input_events(file, buffer, length);
    if (file->kind == FILE_EVENT) return event_read(file, buffer, length);
    if (file->kind == FILE_AUDIO) return audio_read(file, buffer, length);
    if (file->kind == FILE_DEVICES) return device_watch_read(file, buffer, length);
    if (file->kind == FILE_UNIX) return unix_read(file, buffer, length, 0, 0);
    if (length > IO_MAX) length = IO_MAX;
    if (!user_buffer_ok(buffer, length, true)) return -EFAULT;
    if (file->kind == FILE_INPUT) {
        /* On the stack: a line of keyboard input is short. */
        char chunk[512];
        if (length > sizeof(chunk)) length = sizeof(chunk);   /* a short read is allowed */
        int64_t n = read_input(chunk, length);
        if (n > 0 && !copy_to_user(buffer, chunk, n)) return -EFAULT;
        return n;
    }
    if (file->kind == FILE_PTY_SLAVE) {
        int64_t error = pty_may_use(file->pty, PTY_READ);
        if (error) return error;
    }
    if (file->kind == FILE_PIPE_READ || is_pty(file)) {
        /* Up to a whole pipe's worth at once. A kill waits for the call
           to end (in_syscall), so this buffer is always freed. */
        char *chunk = kmalloc(length ? length : 1);
        if (chunk == NULL) return -ENOMEM;
        bool nonblock = file->flags & O_NONBLOCK;
        int64_t n = is_pty(file) ? pty_read(file->pty, file->kind == FILE_PTY_MASTER, chunk, length, nonblock)
                                 : pipe_read(file->pipe, chunk, length, nonblock);
        if (n > 0 && !copy_to_user(buffer, chunk, n)) n = -EFAULT;
        kfree(chunk);
        return n;
    }
    /* Read into the kernel's own buffer, then copy it out: the disk driver
       must not write to user memory itself (SMAP would stop it). */
    void *data = kmalloc(length ? length : 1);
    if (data == NULL) return -ENOMEM;
    int64_t n = vfs_read(&file->node, file->offset, data, length);
    if (n < 0) n = -EIO;
    if (n > 0 && !copy_to_user(buffer, data, n)) n = -EFAULT;
    kfree(data);
    if (n > 0) file->offset += n;
    return n;
}

static int64_t write_fd(uint64_t fd, uint64_t data, uint64_t length) {
    struct open_file *f = get_file(fd);
    if (f == NULL) return -EBADF;
    if (f->kind != FILE_SOCKET && !can_write(f)) return -EBADF;
    if (f->kind == FILE_DIR) return -EBADF;
    if (f->kind == FILE_SHM || f->kind == FILE_DISPLAY) return -EINVAL;             /* use mmap */
    if (f->kind == FILE_CHANNEL || f->kind == FILE_LISTENER) return -EINVAL;        /* channel_send */
    if (f->kind == FILE_EVENT) return event_write(f, data, length);
    if (f->kind == FILE_AUDIO) return audio_write(f, data, length);
    if (f->kind == FILE_UNIX) return unix_write(f, data, length, 0, NULL);
    if (length > IO_MAX) length = IO_MAX;
    if (f->kind == FILE_SOCKET) return socket_write(f, data, length, addr_v4(0), 0);
    int64_t n = f->kind == FILE_PTY_SLAVE ? pty_may_use(f->pty, PTY_WRITE) : 0;
    if (n) return n;
    void *copy;
    n = copy_in(data, length, &copy);
    if (n) return n;
    n = (int64_t)length;
    if (f->kind == FILE_OUTPUT || f->kind == FILE_ERRORS) {
        print_bytes(copy, length, f->kind == FILE_ERRORS);
    } else if (f->kind == FILE_PIPE_WRITE) {
        n = pipe_write(f->pipe, copy, length, f->flags & O_NONBLOCK);
        /* Nobody will ever read it: SIGPIPE, which ends the program
           unless it catches or ignores it; then the call says EPIPE. */
        if (n == -EPIPE) thread_signal(thread_current()->id, SIGPIPE);
    } else if (is_pty(f)) {
        n = pty_write(f->pty, f->kind == FILE_PTY_MASTER, copy, length, f->flags & O_NONBLOCK);
    } else {
        bool append = f->flags & O_APPEND;
        if (!append && f->offset > INT64_MAX - length) {        /* no file is that long */
            kfree(copy);
            return -EFBIG;
        }
        n = vfs_write(&f->node, append ? VFS_APPEND : f->offset, copy, length);
        if (n < 0) n = -EIO;
        if (append) f->offset = f->node.size;
        else if (n > 0) f->offset += n;
    }
    kfree(copy);
    return n;
}

int64_t sys_write(struct interrupt_frame *f) {
    return write_fd(ARG1, ARG2, ARG3);
}

int64_t sys_close(struct interrupt_frame *f) {
    return close_fd(ARG1);
}

int64_t sys_lseek(struct interrupt_frame *f) {
    int64_t offset = (int64_t)ARG2;
    uint64_t whence = ARG3;
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (file->kind == FILE_DIR) {                   /* only rewinddir and seekdir */
        if (whence != SEEK_SET || offset < 0) return -EINVAL;
        file->offset = (uint64_t)offset;
        return offset;
    }
    if (file->kind != FILE_DISK) return -ESPIPE;
    if (whence > SEEK_END) return -EINVAL;
    int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)file->offset
                                                               : (int64_t)file->node.size;
    int64_t to;
    if (__builtin_add_overflow(base, offset, &to)) return -EOVERFLOW;
    if (to < 0) return -EINVAL;
    file->offset = (uint64_t)to;
    return to;
}

int64_t sys_ftruncate(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (file->kind == FILE_SHM) return can_write(file) ? mem_object_resize(file->object, ARG2) : -EINVAL;
    if (file->kind != FILE_DISK || !can_write(file)) return -EINVAL;
    if (ARG2 == file->node.size) return 0;
    /* The file systems can only empty a file for now. */
    if (ARG2 != 0) return -ENOTSUP;
    return vfs_truncate(&file->node) ? 0 : -EIO;
}

/* ---- dup, fcntl -------------------------------------------------------------- */

static int64_t dup_from(uint64_t fd, int from, bool cloexec) {
    struct thread *t = process_current();
    struct open_file *f = get_file(fd);
    if (f == NULL) return -EBADF;
    lock_acquire(&t->files_lock);
    int to = free_fd_from(t, from);
    if (to >= 0) {
        share_file(f, t, to);
        t->fd_flags[to] = cloexec ? FD_CLOEXEC : 0;
    }
    lock_release(&t->files_lock);
    return to;
}

int64_t sys_dup(struct interrupt_frame *f) {
    return dup_from(ARG1, 0, false);
}

/* dup2(fd, to): make `to` the same open file as `fd`, closing what was there. */
int64_t sys_dup2(struct interrupt_frame *f) {
    uint64_t fd = ARG1, to = ARG2;
    struct thread *t = process_current();
    struct open_file *file = get_file(fd);
    if (file == NULL || to >= MAX_FILES) return -EBADF;
    if (fd == to) return (int64_t)to;
    lock_acquire(&t->files_lock);
    struct open_file *old = t->files[to];
    if (old == FILE_RESERVED) {                 /* another thread's pipe() is filling it */
        lock_release(&t->files_lock);
        return -EBUSY;                          /* as Linux */
    }
    share_file(file, t, (int)to);
    t->fd_flags[to] = 0;
    lock_release(&t->files_lock);
    if (old) free_file(old);
    return (int64_t)to;
}

int64_t sys_fcntl(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint64_t fd = ARG1;
    struct open_file *file = get_file(fd);
    if (file == NULL) return -EBADF;
    switch (ARG2) {
    case F_DUPFD:
        return ARG3 >= MAX_FILES ? -EINVAL : dup_from(fd, (int)ARG3, false);
    case F_GETFD:
        return __atomic_load_n(&t->fd_flags[fd], __ATOMIC_RELAXED);
    case F_SETFD:
        lock_acquire(&t->files_lock);
        if (t->files[fd] == file) t->fd_flags[fd] = ARG3 & FD_CLOEXEC;   /* not closed meanwhile */
        lock_release(&t->files_lock);
        return 0;
    case F_GETFL:
        return file->flags;
    case F_SETFL: {
        int keep = ~(O_APPEND | O_NONBLOCK), want = (int)(ARG3 & (O_APPEND | O_NONBLOCK));
        int old = __atomic_load_n(&file->flags, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(&file->flags, &old, (old & keep) | want, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
        return 0;
    }
    case F_ADD_SEALS:
        if (file->kind != FILE_SHM || !can_write(file)) return -EINVAL;
        return mem_object_add_seals(file->object, (uint32_t)ARG3);
    case F_GET_SEALS:
        return file->kind == FILE_SHM ? mem_object_seals(file->object) : -EINVAL;
    }
    return -EINVAL;
}

/* ---- poll ------------------------------------------------------------------- */

#define POLL_MAX 64                         /* descriptors in one call: 512 bytes on the stack */
#define POLL_RECHECK_NS 10000000ull         /* keys have no wake-up: look every 10 ms */
#define POLL_FOREVER_NS 1000000000ull       /* -1: wait in 1-second rounds, for ever */

/* What `f` would do now, as POLL bits. Sets *recheck for kinds that have
   no poll_notify hook. */
static int file_poll(struct open_file *f, bool *recheck) {
    switch (f->kind) {
    case FILE_PIPE_READ:  return pipe_poll(f->pipe, false);
    case FILE_PIPE_WRITE: return pipe_poll(f->pipe, true);
    case FILE_SOCKET:
        return socket_poll(f->socket);
    case FILE_INPUT: {
        struct thread *t = process_current();
        /* A pipe or file given at start, or no input at all: read never
           waits (0 is end of file, which counts as readable). */
        if (t->input || !t->keyboard_input) return POLLIN;
        if (typed_offset < typed_length || keyboard_has_key()) return POLLIN;
        *recheck = true;
        return 0;
    }
    case FILE_OUTPUT:
    case FILE_ERRORS:     return POLLOUT;
    case FILE_CHANNEL:    return channel_poll(f->channel, f->side);
    case FILE_LISTENER:   return channel_listener_poll(f->listener);
    case FILE_DISPLAY:    return display_has_input() ? POLLIN : 0;
    case FILE_PTY_MASTER: return pty_poll(f->pty, true);
    case FILE_PTY_SLAVE:  return pty_poll(f->pty, false);
    case FILE_EVENT:      return eventfd_poll(f->event);
    case FILE_UNIX:       return unix_poll(f->unix_socket);
    case FILE_AUDIO:      return sound_poll(f->audio);
    case FILE_DEVICES:    return devices_generation() != f->offset ? POLLIN : 0;
    case FILE_DISK:
    case FILE_DIR:
    case FILE_SHM:        break;
    }
    return (can_read(f) ? POLLIN : 0) | (can_write(f) ? POLLOUT : 0);   /* never wait */
}

int64_t sys_poll(struct interrupt_frame *f) {
    uint64_t address = ARG1, count = ARG2;
    int timeout = (int)ARG3;                /* ms; -1 (any negative): no limit */
    if (count > POLL_MAX) return -EINVAL;
    struct pollfd fds[POLL_MAX];
    if (count > 0 && !copy_from_user(fds, address, count * sizeof(struct pollfd))) return -EFAULT;
    uint64_t give_up = timeout > 0 ? tsc_now() + ns_to_tsc((uint64_t)timeout * 1000000ull) : 0;
    int ready;
    for (;;) {
        uint64_t generation = poll_generation();   /* before looking: no notify is missed */
        bool recheck = false;
        ready = 0;
        for (uint64_t i = 0; i < count; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;            /* ignored, as POSIX says */
            struct open_file *file = get_file((uint64_t)fds[i].fd);
            if (file == NULL) {
                fds[i].revents = POLLNVAL;
            } else {
                /* Errors and hang-ups are reported whether asked for or not. */
                int events = file_poll(file, &recheck);
                fds[i].revents = (short)(events & (fds[i].events | POLLERR | POLLHUP));
                /* Give the file back now. A call may only borrow a few at
                   once, and poll looks at up to 64, again and again while
                   it waits: with more than four, the fifth was reported as
                   not open (POLLNVAL). The fuzzer found it (item 72).
                   poll borrows nothing else, so this returns only `file`. */
                syscall_put_borrowed(thread_current());
            }
            if (fds[i].revents) ready++;
        }
        if (ready > 0 || timeout == 0) break;
        uint64_t wait = POLL_FOREVER_NS;
        if (timeout > 0) {
            uint64_t now = tsc_now();
            if (now >= give_up) break;
            wait = tsc_to_us(give_up - now) * 1000ull + 1;
        }
        if (recheck && wait > POLL_RECHECK_NS) wait = POLL_RECHECK_NS;
        if (!poll_wait(generation, wait)) return timeout < 0 ? -EINTR : -EINTR_TIMED;
    }
    if (count > 0 && !copy_to_user(address, fds, count * sizeof(struct pollfd))) return -EFAULT;
    return ready;
}
