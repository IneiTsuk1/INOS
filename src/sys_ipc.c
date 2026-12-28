/* System calls with which programs talk to each other: pipes, shared memory
   objects, channels, eventfd and Unix sockets. */
#include "syscall_internal.h"
#include "open_file.h"
#include "caps.h"
#include "channel.h"
#include "eventfd.h"
#include "heap.h"
#include "path.h"
#include "perm.h"
#include "pipe.h"
#include "shm.h"
#include "string.h"
#include "thread.h"
#include "unixsock.h"
#include "vfs.h"

/* ---- Pipes ------------------------------------------------------------------- */

static int64_t make_pipe(uint64_t fds_address, int flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;
    struct pipe *p = pipe_create();
    struct open_file *r = new_file(FILE_PIPE_READ, O_RDONLY | (flags & O_NONBLOCK));
    struct open_file *w = new_file(FILE_PIPE_WRITE, O_WRONLY | (flags & O_NONBLOCK));
    if (p == NULL || r == NULL || w == NULL) {
        kfree(r);
        kfree(w);
        if (p) {                                /* closing both ends frees the whole pipe */
            pipe_close(p, false);
            pipe_close(p, true);
        }
        return -ENOMEM;
    }
    r->pipe = w->pipe = p;
    return install_pair(fds_address, r, w, flags & O_CLOEXEC);
}

int64_t sys_pipe(struct interrupt_frame *f) {
    return make_pipe(ARG1, 0);
}

int64_t sys_pipe2(struct interrupt_frame *f) {
    return make_pipe(ARG1, (int)ARG2);
}

/* ---- Shared memory objects --------------------------------------------------- */

/* shm_open(name, flags, mode): a shared memory object, by name. mmap it
   with MAP_SHARED; ftruncate sets its size. The mode counts as a file's does. */
int64_t sys_shm_open(struct interrupt_frame *f) {
    int flags = (int)ARG2;
    char name[64];
    int64_t error = copy_string_from_user(name, ARG1, sizeof(name));
    if (error < 0) return error == -ENAMETOOLONG ? -EINVAL : error;
    int access = flags & O_ACCMODE;
    if (access != O_RDONLY && access != O_RDWR) return -EINVAL;
    struct open_file *file = new_file(FILE_SHM, access);
    if (file == NULL) return -ENOMEM;
    error = shm_open_object(name, flags & O_CREAT, flags & O_EXCL,
                            (flags & O_TRUNC) && access == O_RDWR, access == O_RDWR,
                            (uint16_t)(ARG3 & 0777 & ~process_current()->umask), &file->object);
    if (error) {
        kfree(file);
        return error;
    }
    int64_t fd = install_file(file, true);      /* POSIX: FD_CLOEXEC is set */
    if (fd < 0) free_file(file);                /* and lets go of the object */
    return fd;
}

int64_t sys_shm_unlink(struct interrupt_frame *f) {
    char name[64];
    int64_t error = copy_string_from_user(name, ARG1, sizeof(name));
    if (error < 0) return error == -ENAMETOOLONG ? -EINVAL : error;
    return shm_unlink_name(name);
}

/* ---- Channels ------------------------------------------------------------------ */

static struct channel_peer caller(void) {
    struct thread *p = process_current();
    return (struct channel_peer){
        .pid = p->id, .uid = p->euid, .gid = p->egid, .denied = p->denied, .caps = caps_of(p),
    };
}

static int64_t channel_name(uint64_t address, char *name) {
    int64_t error = copy_string_from_user(name, address, CHANNEL_NAME_MAX);
    return error == -ENAMETOOLONG ? -EINVAL : error;
}

int64_t sys_channel_listen(struct interrupt_frame *f) {
    char name[CHANNEL_NAME_MAX];
    int64_t error = channel_name(ARG1, name);
    if (error) return error;
    struct channel_peer me = caller();
    struct open_file *file = new_file(FILE_LISTENER, O_RDWR);
    if (file == NULL) return -ENOMEM;
    error = channel_listen(name, &me, &file->listener);
    if (error) {
        kfree(file);
        return error;
    }
    int64_t fd = install_file(file, true);
    if (fd < 0) free_file(file);
    return fd;
}

int64_t sys_channel_connect(struct interrupt_frame *f) {
    char name[CHANNEL_NAME_MAX];
    int64_t error = channel_name(ARG1, name);
    if (error) return error;
    struct channel_peer me = caller();
    struct open_file *file = new_file(FILE_CHANNEL, O_RDWR);
    if (file == NULL) return -ENOMEM;
    error = channel_connect(name, &me, process_current()->app, &file->channel);
    if (error) {
        kfree(file);
        return error;
    }
    file->side = 0;
    int64_t fd = install_file(file, true);
    if (fd < 0) free_file(file);
    return fd;
}

/* channel_app(channel, buffer, size): the folder of the app that connected to us,
   or "" if it was none: how the desktop knows whose settings to give. Unlike the
   process, that cannot change: it is from the moment of the connection. The
   length, or -ERANGE. */
int64_t sys_channel_app(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (file->kind != FILE_CHANNEL || file->side != 1) return -EINVAL;
    const char *app = channel_app(file->channel);
    size_t length = strlen(app);
    if (ARG3 <= length) return -ERANGE;
    return copy_to_user(ARG2, app, length + 1) ? (int64_t)length : -EFAULT;
}

int64_t sys_channel_accept(struct interrupt_frame *f) {
    struct open_file *l = get_file(ARG1);
    if (l == NULL) return -EBADF;
    if (l->kind != FILE_LISTENER) return -EINVAL;
    struct open_file *file = new_file(FILE_CHANNEL, O_RDWR);
    if (file == NULL) return -ENOMEM;
    int64_t error = channel_accept(l->listener, l->flags & O_NONBLOCK, &file->channel);
    if (error) {
        kfree(file);
        return error;
    }
    file->side = 1;
    int64_t fd = install_file(file, true);
    if (fd < 0) free_file(file);
    return fd;
}

/* May a message (on a channel or a Unix socket) carry this open file? Only
   files, pipes, shared memory and eventfds: a channel or socket sent through
   itself would never be freed. */
static bool may_be_carried(const struct open_file *f) {
    return f->kind == FILE_DISK || f->kind == FILE_SHM || f->kind == FILE_PIPE_READ ||
           f->kind == FILE_PIPE_WRITE || f->kind == FILE_EVENT;
}

/* channel_send(channel, data, length, fd): a message of 1 to
   CHANNEL_MESSAGE_MAX bytes, and with fd >= 0 the open file behind it: the
   receiver gets a descriptor of its own for the same file. */
int64_t sys_channel_send(struct interrupt_frame *f) {
    struct open_file *c = get_file(ARG1), *carried = NULL;
    uint64_t length = ARG3;
    int fd = (int)ARG4;
    if (c == NULL) return -EBADF;
    if (c->kind != FILE_CHANNEL || length == 0) return -EINVAL;
    if (length > CHANNEL_MESSAGE_MAX) return -EMSGSIZE;
    if (fd >= 0) {
        carried = get_file((uint64_t)fd);
        if (carried == NULL) return -EBADF;
        if (!may_be_carried(carried)) return -EINVAL;
    }
    struct channel_message *m = kmalloc(sizeof(*m) + length);
    if (m == NULL) return -ENOMEM;
    m->length = (uint32_t)length;
    m->file = carried;
    int64_t error = copy_from_user(m->data, ARG2, length) ? 0 : -EFAULT;
    if (error == 0) {
        if (carried) __atomic_add_fetch(&carried->refs, 1, __ATOMIC_RELAXED);     /* the message's */
        error = channel_send(c->channel, c->side, m, c->flags & O_NONBLOCK);
        if (error && carried) free_file(carried);
    }
    if (error) kfree(m);
    return error ? error : (int64_t)length;
}

/* channel_receive(channel, buffer, size, fd): the next message's length,
   or 0 if the other end is closed. *fd is a descriptor for the file it
   carried, or -1 (also if we have no room for one more descriptor). */
int64_t sys_channel_receive(struct interrupt_frame *f) {
    struct open_file *c = get_file(ARG1);
    uint64_t size = ARG3 < CHANNEL_MESSAGE_MAX ? ARG3 : CHANNEL_MESSAGE_MAX;
    if (c == NULL) return -EBADF;
    if (c->kind != FILE_CHANNEL) return -EINVAL;
    if (!user_buffer_ok(ARG2, size, true) || (ARG4 && !user_buffer_ok(ARG4, sizeof(int), true))) return -EFAULT;
    struct channel_message *m;
    int64_t error = channel_receive(c->channel, c->side, (uint32_t)size, c->flags & O_NONBLOCK, &m);
    if (error) return error;
    int64_t length = m ? m->length : 0;
    int fd = -1;
    if (m && m->file) {
        if (ARG4) fd = (int)install_file(m->file, true);
        if (fd < 0) {
            free_file(m->file);
            fd = -1;
        }
    }
    bool ok = m == NULL || copy_to_user(ARG2, m->data, m->length);
    if (ARG4 && !copy_to_user(ARG4, &fd, sizeof(fd))) ok = false;
    kfree(m);
    if (!ok && fd >= 0) close_fd((uint64_t)fd);
    return ok ? length : -EFAULT;
}

int64_t sys_channel_peer(struct interrupt_frame *f) {
    struct open_file *c = get_file(ARG1);
    if (c == NULL) return -EBADF;
    if (c->kind != FILE_CHANNEL) return -EINVAL;
    struct channel_peer peer;
    channel_get_peer(c->channel, c->side, &peer);
    return copy_to_user(ARG2, &peer, sizeof(peer)) ? 0 : -EFAULT;
}

/* ---- eventfd ------------------------------------------------------------------- */

int64_t sys_eventfd(struct interrupt_frame *f) {
    int flags = (int)ARG2;
    if (flags & ~(EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC)) return -EINVAL;
    struct open_file *file = new_file(FILE_EVENT, O_RDWR | (flags & O_NONBLOCK));
    if (file == NULL) return -ENOMEM;
    file->event = eventfd_create((uint32_t)ARG1, flags & EFD_SEMAPHORE);
    if (file->event == NULL) {
        kfree(file);
        return -ENOMEM;
    }
    int64_t fd = install_file(file, flags & O_CLOEXEC);
    if (fd < 0) free_file(file);
    return fd;
}

int64_t event_read(struct open_file *file, uint64_t buffer, uint64_t length) {
    uint64_t value;
    if (length < sizeof(value)) return -EINVAL;
    if (!user_buffer_ok(buffer, sizeof(value), true)) return -EFAULT;
    int64_t error = eventfd_read(file->event, file->flags & O_NONBLOCK, &value);
    if (error) return error;
    return copy_to_user(buffer, &value, sizeof(value)) ? (int64_t)sizeof(value) : -EFAULT;
}

int64_t event_write(struct open_file *file, uint64_t data, uint64_t length) {
    uint64_t value;
    if (length < sizeof(value)) return -EINVAL;
    if (!copy_from_user(&value, data, sizeof(value))) return -EFAULT;
    int64_t error = eventfd_write(file->event, file->flags & O_NONBLOCK, value);
    return error ? error : (int64_t)sizeof(value);
}

/* ---- Unix sockets --------------------------------------------------------------- */

static struct unix_peer unix_caller(void) {
    struct thread *p = process_current();
    return (struct unix_peer){
        .pid = p->id, .uid = p->euid, .gid = p->egid, .denied = p->denied, .caps = caps_of(p),
    };
}

static struct unix_socket *get_unix_socket(uint64_t fd, int64_t *error) {
    struct open_file *f = get_file(fd);
    *error = f == NULL ? -EBADF : f->kind != FILE_UNIX ? -ENOTSOCK : 0;
    return *error ? NULL : f->unix_socket;
}

/* An open file for `s`, or NULL (then s is closed). */
static struct open_file *unix_file(struct unix_socket *s, int flags) {
    struct open_file *f = new_file(FILE_UNIX, O_RDWR | (flags & O_NONBLOCK));
    if (f == NULL) unix_close(s, drop_file);
    else f->unix_socket = s;
    return f;
}

static int64_t unix_fd(struct unix_socket *s, int flags) {
    struct open_file *f = unix_file(s, flags);
    if (f == NULL) return -ENOMEM;
    int64_t fd = install_file(f, flags & O_CLOEXEC);
    if (fd < 0) free_file(f);
    return fd;
}

/* socketpair(type, fds): two sockets, connected to each other. */
int64_t sys_socketpair(struct interrupt_frame *f) {
    int flags = (int)ARG1 & (SOCK_NONBLOCK | SOCK_CLOEXEC), type = (int)ARG1 & ~flags;
    struct unix_peer me = unix_caller();
    struct unix_socket *ends[2];
    int64_t error = unix_pair(type, &me, ends);
    if (error) return error;
    struct open_file *a = unix_file(ends[0], flags), *b = unix_file(ends[1], flags);
    if (a == NULL || b == NULL) {
        free_file(a);
        free_file(b);
        return -ENOMEM;
    }
    return install_pair(ARG2, a, b, flags & O_CLOEXEC);
}

int64_t sys_unix_socket(struct interrupt_frame *f) {
    int flags = (int)ARG1 & (SOCK_NONBLOCK | SOCK_CLOEXEC), type = (int)ARG1 & ~flags;
    struct unix_socket *s;
    int64_t error = unix_create(type, &s);
    return error ? error : unix_fd(s, flags);
}

/* unix_bind(fd, path): give it a name. The name is a path, and the rules for
   making a file there hold, but no file appears: the name is gone when the
   socket is closed, so none is ever left behind by a crash. */
int64_t sys_unix_bind(struct interrupt_frame *f) {
    int64_t error;
    struct unix_socket *s = get_unix_socket(ARG1, &error);
    char path[PATH_MAX];
    struct vfs_node node;
    if (s == NULL) return error;
    if ((error = user_path(ARG2, path)) != 0) return error;
    if (vfs_find_link(path, &node)) return -EADDRINUSE;
    if ((error = may_change_entry(path, NULL)) != 0) return error;
    struct thread *p = process_current();
    return unix_bind(s, path, p->euid, p->egid, (uint16_t)(0777 & ~p->umask));
}

int64_t sys_unix_listen(struct interrupt_frame *f) {
    int64_t error;
    struct unix_socket *s = get_unix_socket(ARG1, &error);
    struct unix_peer me = unix_caller();
    return s == NULL ? error : unix_listen(s, (int)ARG2, &me);
}

int64_t sys_unix_accept(struct interrupt_frame *f) {
    struct open_file *l = get_file(ARG1);
    int flags = (int)ARG2;
    struct unix_socket *s;
    if (l == NULL) return -EBADF;
    if (l->kind != FILE_UNIX) return -ENOTSOCK;
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    if (free_fd(process_current()) < 0) return -EMFILE;     /* no room for it: leave it waiting */
    int64_t error = unix_accept(l->unix_socket, l->flags & O_NONBLOCK, &s);
    return error ? error : unix_fd(s, flags);
}

/* unix_connect(fd, path): needs write permission on the name, as on a file,
   and search permission on the directories before it. */
int64_t sys_unix_connect(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    char path[PATH_MAX], parent[PATH_MAX];
    struct vfs_node dir;
    if (file == NULL) return -EBADF;
    if (file->kind != FILE_UNIX) return -ENOTSOCK;
    int64_t error = user_path(ARG2, path);
    if (error) return error;
    parent_of(path, parent);
    if (!vfs_find(parent, &dir)) return path_error(path);
    if (!perm_may(&dir, PERM_EXEC)) return -EACCES;
    struct unix_peer me = unix_caller();
    return unix_connect(file->unix_socket, path, &me, file->flags & O_NONBLOCK);
}

/* A write moves all of `length` (at most IO_MAX) or nothing. */
int64_t unix_write(struct open_file *file, uint64_t data, uint64_t length, int flags,
                          struct open_file *carried) {
    if (length > UNIX_MESSAGE_MAX) {
        if (!unix_is_stream(file->unix_socket)) return -EMSGSIZE;
        length = UNIX_MESSAGE_MAX;              /* a short write is allowed */
    }
    struct unix_message *m = kmalloc(sizeof(*m) + length);
    if (m == NULL) return -ENOMEM;
    m->length = (uint32_t)length;
    m->taken = 0;
    m->file = carried;
    if (!copy_from_user(m->data, data, length)) {
        kfree(m);
        return -EFAULT;
    }
    if (carried) __atomic_add_fetch(&carried->refs, 1, __ATOMIC_RELAXED);     /* the message's */
    int64_t error = unix_send(file->unix_socket, m, (file->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT));
    if (error) {
        kfree(m);
        if (carried) free_file(carried);
        if (error == -EPIPE && !(flags & MSG_NOSIGNAL)) thread_signal(thread_current()->id, SIGPIPE);
        return error;
    }
    return (int64_t)length;
}

/* With `fd_address`: a descriptor for the file that came along goes there, or
   -1. Without, such a file is dropped. */
int64_t unix_read(struct open_file *file, uint64_t buffer, uint64_t length, int flags,
                         uint64_t fd_address) {
    if (length > UNIX_MESSAGE_MAX) length = UNIX_MESSAGE_MAX;
    if (!user_buffer_ok(buffer, length, true) ||
        (fd_address && !user_buffer_ok(fd_address, sizeof(int), true))) return -EFAULT;
    void *data = kmalloc(length ? length : 1), *came = NULL;
    if (data == NULL) return -ENOMEM;
    int64_t n = unix_receive(file->unix_socket, data, (uint32_t)length, flags & MSG_PEEK,
                             (file->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT), &came);
    int fd = -1;
    if (came) {
        if (fd_address) fd = (int)install_file(came, true);
        if (fd < 0) {                           /* not asked for, or no room for it */
            free_file(came);
            fd = -1;
        }
    }
    bool ok = n <= 0 || copy_to_user(buffer, data, (uint64_t)n);
    if (n >= 0 && fd_address && !copy_to_user(fd_address, &fd, sizeof(fd))) ok = false;
    kfree(data);
    if (!ok && fd >= 0) close_fd((uint64_t)fd);
    return ok ? n : -EFAULT;
}

/* unix_send(fd, data, length, flags, carried): carried is a descriptor whose
   open file goes along, or -1. */
int64_t sys_unix_send(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1), *carried = NULL;
    int flags = (int)ARG4, fd = (int)ARG5;
    if (file == NULL) return -EBADF;
    if (file->kind != FILE_UNIX) return -ENOTSOCK;
    if (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL)) return -EINVAL;
    if (fd >= 0) {
        carried = get_file((uint64_t)fd);
        if (carried == NULL) return -EBADF;
        if (!may_be_carried(carried)) return -EINVAL;
        if (ARG3 == 0) return -EINVAL;          /* it goes with a byte */
    }
    return unix_write(file, ARG2, ARG3, flags, carried);
}

/* unix_receive(fd, buffer, size, flags, &carried). */
int64_t sys_unix_receive(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (file->kind != FILE_UNIX) return -ENOTSOCK;
    if (ARG4 & ~(uint64_t)(MSG_DONTWAIT | MSG_PEEK)) return -EINVAL;
    return unix_read(file, ARG2, ARG3, (int)ARG4, ARG5);
}

int64_t sys_unix_shutdown(struct interrupt_frame *f) {
    int64_t error;
    struct unix_socket *s = get_unix_socket(ARG1, &error);
    if (s == NULL) return error;
    if (ARG2 > SHUT_RDWR) return -EINVAL;
    return unix_shutdown(s, ARG2 != SHUT_WR, ARG2 != SHUT_RD);
}

int64_t sys_unix_peer(struct interrupt_frame *f) {
    int64_t error;
    struct unix_socket *s = get_unix_socket(ARG1, &error);
    struct unix_peer peer;
    if (s == NULL) return error;
    if ((error = unix_get_peer(s, &peer)) != 0) return error;
    return copy_to_user(ARG2, &peer, sizeof(peer)) ? 0 : -EFAULT;
}
