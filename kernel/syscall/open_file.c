/* Open files and descriptors (open_file.h): what the system calls for files,
   sockets, channels and the rest have in common. The calls themselves are in
   the sys_*.c files. */
#include "syscall_internal.h"
#include "open_file.h"
#include "channel.h"
#include "display.h"
#include "eventfd.h"
#include "heap.h"
#include "lock.h"
#include "pipe.h"
#include "print.h"
#include "pty.h"
#include "shm.h"
#include "socket.h"
#include "sound.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "unixsock.h"
#include "vfs.h"

/* A zeroed open file of this kind, with one user. */
struct open_file *new_file(enum file_kind kind, int flags) {
    struct open_file *f = kmalloc(sizeof(*f));
    if (f == NULL) return NULL;
    memset(f, 0, sizeof(*f));
    f->kind = kind;
    f->flags = flags;
    f->refs = 1;
    return f;
}

bool syscall_open_standard(struct thread *t) {
    static const enum file_kind kinds[3] = { FILE_INPUT, FILE_OUTPUT, FILE_ERRORS };
    for (int fd = 0; fd < 3; fd++) {
        struct open_file *f = new_file(kinds[fd], fd == STDIN ? O_RDONLY : O_WRONLY);
        if (f == NULL) return false;             /* the reaper frees the others */
        t->files[fd] = f;
    }
    return true;
}

/* ---- Descriptors ------------------------------------------------------------- */

/* The open file with number `fd`, or NULL if there is none. The table is
   the process's, and its other threads may close the descriptor at any
   moment: so the call borrows a reference, which syscall_dispatch gives
   back when the call ends (syscall_put_borrowed). */
struct open_file *get_file(uint64_t fd) {
    if (fd >= MAX_FILES) return NULL;
    struct thread *me = thread_current(), *p = thread_process(me);
    if (me->borrowed_count == (int)(sizeof(me->borrowed) / sizeof(me->borrowed[0]))) {
        kprintf_error("[kernel] get_file: too many files in one call\n");
        return NULL;
    }
    lock_acquire(&p->files_lock);
    struct open_file *f = p->files[fd];
    if (!real_file(f)) f = NULL;
    else __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
    lock_release(&p->files_lock);
    if (f) me->borrowed[me->borrowed_count++] = f;
    return f;
}

void syscall_put_borrowed(struct thread *t) {
    while (t->borrowed_count > 0) {
        struct open_file *f = t->borrowed[--t->borrowed_count];
        t->borrowed[t->borrowed_count] = NULL;
        free_file(f);
    }
}

/* The lowest free descriptor from `from` on, within RLIMIT_NOFILE, or -EMFILE. */
int free_fd_from(struct thread *t, int from) {
    uint64_t limit = t->limits[RLIMIT_NOFILE].rlim_cur;
    if (limit > MAX_FILES) limit = MAX_FILES;
    for (int i = from; i < (int)limit; i++) {
        if (t->files[i] == NULL) return i;
    }
    return -EMFILE;
}

int free_fd(struct thread *t) {
    return free_fd_from(t, 0);
}

/* Put `f` in the process's lowest free slot. The descriptor, or -EMFILE
   (and f is still the caller's). */
int64_t install_file(struct open_file *f, bool cloexec) {
    struct thread *t = process_current();
    lock_acquire(&t->files_lock);
    int fd = free_fd(t);
    if (fd >= 0) {
        t->files[fd] = f;
        t->fd_flags[fd] = cloexec ? FD_CLOEXEC : 0;
    }
    lock_release(&t->files_lock);
    return fd;
}

/* Put open file f in slot fd too: one more user of it. */
void share_file(struct open_file *f, struct thread *t, int fd) {
    __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
    t->files[fd] = f;
}

/* Give the process descriptors for both files, and write the two numbers
   at fds_address. On an error neither file is left. */
int64_t install_pair(uint64_t fds_address, struct open_file *a, struct open_file *b, bool cloexec) {
    struct thread *t = process_current();
    /* Take two slots (held, while we copy the numbers out: that may
       sleep, so the lock cannot be kept). */
    lock_acquire(&t->files_lock);
    int first = free_fd(t), second = -EMFILE;
    if (first >= 0) {
        t->files[first] = FILE_RESERVED;
        second = free_fd(t);
        if (second >= 0) t->files[second] = FILE_RESERVED;
        else t->files[first] = NULL;
    }
    lock_release(&t->files_lock);
    int64_t error = second < 0 ? second : 0;
    int fds[2] = { first, second };
    if (error == 0) {
        if (!copy_to_user(fds_address, fds, sizeof(fds))) error = -EFAULT;
        lock_acquire(&t->files_lock);
        t->files[first] = error ? NULL : a;
        t->files[second] = error ? NULL : b;
        t->fd_flags[first] = t->fd_flags[second] = !error && cloexec ? FD_CLOEXEC : 0;
        lock_release(&t->files_lock);
    }
    if (error) {
        free_file(a);
        free_file(b);
    }
    return error;
}

/* ---- Closing ----------------------------------------------------------------- */

/* Let go of one open file: when its last descriptor goes, close it (a
   socket or pipe end) and free it. */
void drop_file(void *file) {
    free_file(file);
}

void free_file(struct open_file *f) {
    if (f == NULL || __atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
    if (f->kind == FILE_SOCKET) socket_close(f->socket);
    if (f->kind == FILE_PIPE_READ || f->kind == FILE_PIPE_WRITE) {
        pipe_close(f->pipe, f->kind == FILE_PIPE_WRITE);
    }
    if (is_pty(f)) pty_close(f->pty, f->kind == FILE_PTY_MASTER);
    if (f->kind == FILE_SHM) mem_object_put(f->object);
    /* A message can carry a file, but never a channel: so this goes one deep. */
    if (f->kind == FILE_CHANNEL) channel_close(f->channel, f->side, drop_file);
    if (f->kind == FILE_LISTENER) channel_stop_listening(f->listener, drop_file);
    if (f->kind == FILE_DISPLAY) display_close();
    if (f->kind == FILE_EVENT) eventfd_free(f->event);
    /* Its messages can carry files too, but no sockets (may_be_carried). */
    if (f->kind == FILE_AUDIO) sound_close(f->audio);
    if (f->kind == FILE_UNIX) unix_close(f->unix_socket, drop_file);
    if (f->kind == FILE_DISK || f->kind == FILE_DIR) vfs_release(&f->node);
    kfree(f);
}

int64_t close_fd(uint64_t fd) {
    if (fd >= MAX_FILES) return -EBADF;
    struct thread *t = process_current();
    lock_acquire(&t->files_lock);
    struct open_file *f = t->files[fd];
    if (real_file(f)) {
        t->files[fd] = NULL;
        t->fd_flags[fd] = 0;
    }
    lock_release(&t->files_lock);
    if (!real_file(f)) return -EBADF;
    free_file(f);               /* a call in another thread may still have it borrowed */
    return 0;
}

void syscall_close_all(struct thread *t) {
    for (int i = 0; i < MAX_FILES; i++) {
        lock_acquire(&t->files_lock);           /* its other threads may not have stopped yet */
        struct open_file *f = t->files[i];
        t->files[i] = NULL;
        lock_release(&t->files_lock);
        if (real_file(f)) free_file(f);
    }
}

void syscall_close_on_exec(struct thread *t) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (real_file(t->files[i]) && (t->fd_flags[i] & FD_CLOEXEC)) {
            free_file(t->files[i]);
            t->files[i] = NULL;
            t->fd_flags[i] = 0;
        }
    }
}

/* ---- A new process ----------------------------------------------------------- */

/* For spawn (process.c): give the child descriptors 0-2. fds[i] is the
   parent's descriptor to pass on as the child's i; -1: the parent's own i.
   The child shares the parent's open file (and its offset), except for a
   pipe end: that gets an open file of its own, so the pipe counts one
   more end, and a reader sees end of file only when every writer, in
   every program, has closed it. */
bool syscall_give_pipe(struct thread *t, int fd, struct pipe *p, bool writer) {
    if (fd < 0 || fd >= MAX_FILES) return false;
    struct open_file *f = new_file(writer ? FILE_PIPE_WRITE : FILE_PIPE_READ, writer ? O_WRONLY : O_RDONLY);
    if (f == NULL) return false;
    pipe_add_end(p, writer);
    f->pipe = p;
    if (real_file(t->files[fd])) free_file(t->files[fd]);
    t->files[fd] = f;
    return true;
}

bool syscall_inherit_files(struct thread *parent, struct thread *child, const int fds[3]) {
    parent = thread_process(parent);
    for (int i = 0; i < 3; i++) {
        int from = fds[i] < 0 ? i : fds[i];
        /* A reference of our own first: another of the parent's threads
           may close the descriptor meanwhile. */
        struct open_file *f = NULL;
        lock_acquire(&parent->files_lock);
        if (from < MAX_FILES && real_file(parent->files[from])) {
            f = parent->files[from];
            __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
        }
        lock_release(&parent->files_lock);
        if (f == NULL) return false;
        if (real_file(child->files[i])) free_file(child->files[i]);
        child->files[i] = NULL;
        if (f->kind == FILE_PIPE_READ || f->kind == FILE_PIPE_WRITE) {
            struct open_file *own = new_file(f->kind, f->flags);
            if (own != NULL) {
                own->pipe = f->pipe;
                pipe_add_end(f->pipe, f->kind == FILE_PIPE_WRITE);
                child->files[i] = own;
            }
            free_file(f);                       /* ours: the child has its own */
            if (own == NULL) return false;
        } else {
            child->files[i] = f;                /* our reference becomes the child's */
        }
    }
    return true;
}

bool syscall_fork_files(struct thread *parent, struct thread *child) {
    /* POSIX: the child's descriptors are the parent's, sharing each open
       file (offset and all). A pipe end closes when its last one goes. */
    parent = thread_process(parent);
    lock_acquire(&parent->files_lock);
    for (int i = 0; i < MAX_FILES; i++) {
        if (!real_file(parent->files[i])) continue;     /* a pipe() not done yet: not copied */
        share_file(parent->files[i], child, i);
        child->fd_flags[i] = parent->fd_flags[i];
    }
    lock_release(&parent->files_lock);
    return true;
}

/* ---- For mmap (mmap.c) ------------------------------------------------------- */

/* For a shared mmap: the pages behind descriptor fd, and whether it was
   opened only for reading. */
int64_t syscall_shared_object(int fd, bool write, struct mem_object **out, bool *read_only) {
    struct open_file *f = fd >= 0 ? get_file((uint64_t)fd) : NULL;
    if (f == NULL) return -EBADF;
    if (f->kind == FILE_DISPLAY) {
        *out = display_object();
        return 0;
    }
    if (f->kind != FILE_DISK && f->kind != FILE_SHM) return -EACCES;
    if (!can_read(f) || (write && !can_write(f))) return -EACCES;
    *read_only = !can_write(f);
    if (f->kind == FILE_SHM) {
        mem_object_get(f->object);
        *out = f->object;
        return 0;
    }
    *out = mem_object_for_file(&f->node);
    return *out ? 0 : -ENOMEM;
}

int64_t syscall_file_node(int fd, struct vfs_node *node) {
    struct open_file *f = fd >= 0 ? get_file((uint64_t)fd) : NULL;
    if (f == NULL) return -EBADF;
    if (f->kind != FILE_DISK) return -EACCES;
    if (!can_read(f)) return -EACCES;
    *node = f->node;
    return 0;
}
