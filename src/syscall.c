#include <stdbool.h>
#include "syscall.h"
#include "caps.h"
#include "syscall_internal.h"
#include "cpu.h"
#include "gdt.h"
#include "thread.h"
#include "timer.h"
#include "tsc.h"
#include "vmm.h"
#include "user.h"
#include "vfs.h"
#include "heap.h"
#include "string.h"
#include "print.h"
#include "path.h"
#include "line.h"
#include "protect.h"
#include "cpu_features.h"
#include "pmm.h"
#include "memory.h"
#include "tlb.h"
#include "socket.h"
#include "storage.h"
#include "pipe.h"
#include "pty.h"
#include "console.h"
#include "signal.h"
#include "mmap.h"
#include "shm.h"
#include "process.h"
#include "lock.h"
#include "poll.h"
#include "keyboard.h"
#include "perm.h"
#include "channel.h"
#include "display.h"
#include "devfs.h"
#include "eventfd.h"
#include "unixsock.h"

/* The system call layer. A program puts a call number in rax and its
   arguments in rdi, rsi, rdx, r10, r8 and r9, and runs syscall (or int
   0x80). syscall_dispatch looks the number up in `table`, below, and calls
   that function with the frame. Every call returns its result, 0 or more,
   or a negative error number (-ENOENT ...): the C library turns that into
   -1 and errno. docs/syscalls.md describes every call. */

/* What a file descriptor stands for. */
enum file_kind {
    FILE_DISK,                      /* a file on a disk, from open      */
    FILE_DIR,                       /* a directory, opened for getdents */
    FILE_INPUT,                     /* standard input: a pipe or keys   */
    FILE_OUTPUT,                    /* standard output                  */
    FILE_ERRORS,                    /* standard error                   */
    FILE_SOCKET,                    /* a socket, from socket or accept (step 51) */
    FILE_PIPE_READ,                 /* the reading end of a pipe        */
    FILE_PIPE_WRITE,                /* the writing end                  */
    FILE_SHM,                       /* a shared memory object (shm_open) */
    FILE_CHANNEL,                   /* one end of a channel             */
    FILE_LISTENER,                  /* where a server accepts channels  */
    FILE_DISPLAY,                   /* the screen, keyboard and mouse   */
    FILE_PTY_MASTER,                /* a pseudo-terminal: the window's end */
    FILE_PTY_SLAVE,                 /* ... and the end programs run on  */
    FILE_EVENT,                     /* a counter (eventfd)              */
    FILE_UNIX,                      /* a Unix socket                    */
};

/* An open file: what open, pipe or socket made. Descriptors point at it
   (thread->files); dup and fork make more descriptors for the same one,
   which share its offset and flags, as POSIX says. */
struct open_file {
    enum file_kind kind;
    struct vfs_node node;           /* FILE_DISK and FILE_DIR            */
    struct socket *socket;          /* FILE_SOCKET only                  */
    struct pipe *pipe;              /* FILE_PIPE_READ and _WRITE only    */
    struct mem_object *object;      /* FILE_SHM only                     */
    struct channel *channel;        /* FILE_CHANNEL only, and which end  */
    int side;
    struct listener *listener;      /* FILE_LISTENER only                */
    struct pty *pty;                /* FILE_PTY_MASTER and _SLAVE only   */
    struct eventfd *event;          /* FILE_EVENT only                   */
    struct unix_socket *unix_socket;    /* FILE_UNIX only                */
    bool timed;                     /* FILE_SOCKET: its reads give up after a time */
    uint64_t offset;                /* where the next read or write goes; a
                                       directory: the next entry's number */
    int flags;                      /* O_ACCMODE bits, O_APPEND, O_NONBLOCK */
    int refs;                       /* descriptors that share it          */
};

/* A descriptor slot taken while a call finishes making its file (pipe):
   not empty, but not a file yet. */
#define FILE_RESERVED ((struct open_file *)1)

static bool real_file(const struct open_file *f) {
    return f != NULL && f != FILE_RESERVED;
}

/* A zeroed open file of this kind, with one user. */
static struct open_file *new_file(enum file_kind kind, int flags) {
    struct open_file *f = kmalloc(sizeof(*f));
    if (f == NULL) return NULL;
    memset(f, 0, sizeof(*f));
    f->kind = kind;
    f->flags = flags;
    f->refs = 1;
    return f;
}

static bool can_read(const struct open_file *f) {
    return (f->flags & O_ACCMODE) != O_WRONLY;
}

static bool can_write(const struct open_file *f) {
    return (f->flags & O_ACCMODE) != O_RDONLY;
}

static bool is_pty(const struct open_file *f) {
    return f->kind == FILE_PTY_MASTER || f->kind == FILE_PTY_SLAVE;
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

/* ---- User memory ----------------------------------------------------------- */

/* Is every byte from `address` to `address + length` user memory?
   Never trust a pointer from a user program: it could point into the
   kernel, or at nothing at all. With `writable`, the kernel is about to
   write there, so the pages must be writable too. */
static bool user_buffer_ok(uint64_t address, uint64_t length, bool writable) {
    if (address + length < address) return false;            /* wraps around */
    if (address + length > USER_SPACE_END) return false;     /* kernel half  */
    for (uint64_t page = address & ~0xFFFull; page < address + length; page += 0x1000) {
        /* Not there yet, but promised (demand paging), or copy-on-write
           after fork? Then map or copy it now. */
        if (!vmm_is_user_page(page, writable) && !vm_populate(page, writable)) return false;
    }
    return true;
}

/* The only ways the kernel touches user memory (step 39). Each checks the
   pointer, then opens the SMAP window just for the copy. Anywhere else, a
   kernel bug that follows a user pointer faults at once. */
/* In a program with threads, another thread could unmap the buffer, or
   fork could make it copy-on-write, between the check and the copy: so
   each holds the memory map (vm_enter) from the check to the end. */
bool copy_from_user(void *to, uint64_t from, uint64_t length) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    bool ok = user_buffer_ok(from, length, false);
    if (ok) {
        user_access_begin();
        memcpy(to, (const void *)from, length);
        user_access_end();
    }
    vm_leave(p, locked);
    return ok;
}

bool copy_to_user(uint64_t to, const void *from, uint64_t length) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    bool ok = user_buffer_ok(to, length, true);
    if (ok) {
        user_access_begin();
        memcpy((void *)to, from, length);
        user_access_end();
    }
    vm_leave(p, locked);
    return ok;
}

int64_t copy_string_from_user(char *out, uint64_t address, size_t size) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);                  /* as copy_from_user */
    int64_t result = -ENAMETOOLONG;
    for (size_t i = 0; i < size; i++) {
        uint64_t at = address + i;
        if ((i == 0 || (at & 0xFFF) == 0) && !user_buffer_ok(at, 1, false)) {
            result = -EFAULT;
            break;
        }
        user_access_begin();
        out[i] = *(const char *)at;
        user_access_end();
        if (out[i] == '\0') {
            result = 0;
            break;
        }
    }
    vm_leave(p, locked);
    return result;
}

/* A kernel copy of `length` bytes of user memory, from kmalloc, or NULL
   if the pointer is bad or memory ran out. kfree it when done. */
static void *copy_in(uint64_t address, uint64_t length) {
    void *copy = kmalloc(length ? length : 1);
    if (copy != NULL && !copy_from_user(copy, address, length)) {
        kfree(copy);
        copy = NULL;
    }
    return copy;
}

int64_t user_path(uint64_t address, char *path) {
    char given[PATH_MAX];
    int64_t error = copy_string_from_user(given, address, sizeof(given));
    if (error) return error;
    if (given[0] == '\0') return -ENOENT;                  /* POSIX: "" is no file */
    return path_resolve(process_current()->cwd, given, path) ? 0 : -ENAMETOOLONG;
}

/* `path` without its last name, in `parent`. */
static void parent_of(const char *path, char *parent) {
    size_t length = strlen(path), cut = 0;
    for (size_t i = 0; i < length; i++) if (path[i] == '/') cut = i;
    memcpy(parent, path, cut);
    parent[cut] = '\0';
    if (cut == 0) memcpy(parent, "/", 2);
}

int64_t path_error(const char *path) {
    char parent[PATH_MAX];
    struct vfs_node n;
    parent_of(path, parent);
    if (!vfs_find(parent, &n)) return strcmp(parent, "/") == 0 ? -ENOENT : path_error(parent);
    if (!n.is_directory) return -ENOTDIR;
    return perm_may(&n, PERM_EXEC) ? -ENOENT : -EACCES;     /* may not look inside */
}

/* May the caller add an entry to, or (with `entry`) take `entry` out of,
   the directory that holds `path`? 0, or why not. Needs write and search
   permission on the directory, and in a sticky one (/tmp) to own the
   entry or the directory. */
static int64_t may_change_entry(const char *path, const struct vfs_node *entry) {
    char parent[PATH_MAX];
    struct vfs_node dir;
    parent_of(path, parent);
    if (!vfs_find(parent, &dir)) return path_error(path);
    if (!dir.is_directory) return -ENOTDIR;
    if (!perm_may(&dir, PERM_WRITE | PERM_EXEC)) return -EACCES;
    if (entry && !perm_sticky_ok(&dir, entry)) return -EPERM;
    return 0;
}

/* A file the caller just made is theirs, with the mode it asked for less
   its umask. (FAT keeps no owners: there it stays as the driver made it.) */
static void give_to_caller(struct vfs_node *node, uint64_t mode) {
    struct thread *p = process_current();
    if (node->ops->setattr == NULL || p == NULL) return;
    vfs_setattr(node, (uint16_t)(mode & 07777 & ~p->umask), p->euid, p->egid);
}

/* ---- File descriptors ------------------------------------------------------- */

static void free_file(struct open_file *f);

/* The open file with number `fd`, or NULL if there is none. The table is
   the process's, and its other threads may close the descriptor at any
   moment: so the call borrows a reference, which syscall_dispatch gives
   back when the call ends (syscall_put_borrowed). */
static struct open_file *get_file(uint64_t fd) {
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
static int free_fd_from(struct thread *t, int from) {
    uint64_t limit = t->limits[RLIMIT_NOFILE].rlim_cur;
    if (limit > MAX_FILES) limit = MAX_FILES;
    for (int i = from; i < (int)limit; i++) {
        if (t->files[i] == NULL) return i;
    }
    return -EMFILE;
}

static int free_fd(struct thread *t) {
    return free_fd_from(t, 0);
}

/* Put `f` in the lowest free slot. Returns the descriptor, or -EMFILE
   (and frees f). */
static int64_t install(struct open_file *f, bool cloexec);

static int64_t write_fd(uint64_t fd, uint64_t data, uint64_t length);

/* Lines typed for a program's standard input, and how far it has read. */
static char typed[LINE_MAX + 1];
static size_t typed_length, typed_offset;

/* End the running program with `code`, telling whoever waits for it. */
__attribute__((noreturn)) void exit_program(int64_t code) {
    struct thread *t = thread_current();
    struct thread *p = thread_process(t);
    if (p != t) {
        /* exit() in one of a program's threads ends the program, with
           this code: its first thread reports it (thread_exit). Unless
           the program is ending already: then the first word stands. */
        lock_acquire(&p->files_lock);           /* one exit() wins (any short lock of the process does) */
        bool first = !p->group_exiting && !__atomic_load_n(&p->threads_ending, __ATOMIC_SEQ_CST);
        if (first) {
            p->group_exit_code = (int)code;
            p->group_exiting = true;
        }
        lock_release(&p->files_lock);
        if (first) thread_kill_signal(p->id, SIGKILL);
        thread_exit();
    }
    if (t->exit_code) *t->exit_code = code;
    if (t->status) t->status->signal = 0;        /* it exited: no signal ended it */
    if (t->prints_for == NULL && t->status == NULL) {   /* started with "start": say so */
        kprintf("[kernel] thread %d exited with code %ld\n", t->id, code);
    }
    thread_exit();                               /* closes its files too */
}

__attribute__((noreturn)) void exit_program_signal(int sig) {
    struct thread *t = thread_current();
    if (t->owner) {
        /* One of a program's threads: the signal ends the program, unless
           it is ending already (and this is its first thread's kill). */
        if (!__atomic_load_n(&t->owner->threads_ending, __ATOMIC_SEQ_CST)) {
            thread_kill_signal(t->owner->id, sig);
        }
        thread_exit();
    }
    if (t->exit_code) *t->exit_code = 128 + sig;  /* as Unix shells report it */
    if (t->status) t->status->signal = sig;
    if (t->prints_for == NULL && t->status == NULL) {
        kprintf("[kernel] thread %d ended by signal %d\n", t->id, sig);
    }
    thread_exit();
}

/* Read standard input: from the pipe, or a line at a time from the
   keyboard, or nothing at all for a program running in the background. */
static int64_t read_input(char *buffer, uint64_t length) {
    struct thread *t = process_current();
    if (t->input) {
        uint64_t left = t->input_length - t->input_offset;
        if (length > left) length = left;
        memcpy(buffer, t->input + t->input_offset, length);
        t->input_offset += length;
        return length;                           /* 0 at the end: end of file */
    }
    if (!t->keyboard_input) return 0;
    if (typed_offset == typed_length) {          /* nothing left: read a line */
        char line[LINE_MAX];
        t->reading_keyboard = true;
        enum line_result result = t->keyboard_no_echo ? line_read_secret(line)
                                                      : line_read("", line, NULL);
        t->reading_keyboard = false;
        if (result == LINE_CANCELLED) exit_program_signal(SIGINT);   /* Ctrl+C */
        if (result == LINE_END) return 0;                             /* Ctrl+D */
        typed_length = strlen(line);
        memcpy(typed, line, typed_length);
        typed[typed_length++] = '\n';
        typed_offset = 0;
    }
    uint64_t left = typed_length - typed_offset;
    if (length > left) length = left;
    memcpy(buffer, typed + typed_offset, length);
    typed_offset += length;
    return length;
}

/* ---- read, write, open, close ----------------------------------------------- */

static int64_t socket_read(const struct open_file *file, uint64_t buffer, uint64_t length,
                           uint64_t address);
static int64_t socket_write(const struct open_file *file, uint64_t data, uint64_t length,
                            struct net_addr to, uint16_t port);

static int64_t event_read(struct open_file *file, uint64_t buffer, uint64_t length);
static int64_t event_write(struct open_file *file, uint64_t data, uint64_t length);
static int64_t unix_read(struct open_file *file, uint64_t buffer, uint64_t length, int flags,
                         uint64_t fd_address);
static int64_t unix_write(struct open_file *file, uint64_t data, uint64_t length, int flags,
                          struct open_file *carried);

static int64_t read_input_events(struct open_file *file, uint64_t buffer, uint64_t length);

static int64_t sys_read(struct interrupt_frame *f) {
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
    if (f->kind == FILE_UNIX) return unix_write(f, data, length, 0, NULL);
    if (length > IO_MAX) length = IO_MAX;
    if (f->kind == FILE_SOCKET) return socket_write(f, data, length, addr_v4(0), 0);
    char *copy = copy_in(data, length);
    if (copy == NULL) return -EFAULT;
    int64_t n = length;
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
        n = vfs_write(&f->node, append ? VFS_APPEND : f->offset, copy, length);
        if (n < 0) n = -EIO;
        if (append) f->offset = f->node.size;
        else if (n > 0) f->offset += n;
    }
    kfree(copy);
    return n;
}

static int64_t sys_write(struct interrupt_frame *f) {
    return write_fd(ARG1, ARG2, ARG3);
}

/* Put `f` in the process's lowest free slot. The descriptor, or -EMFILE
   (and f is still the caller's). */
static int64_t install_file(struct open_file *f, bool cloexec) {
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

static int64_t install(struct open_file *f, bool cloexec) {
    int64_t fd = install_file(f, cloexec);
    if (fd < 0) kfree(f);
    return fd;
}

static int64_t sys_open(struct interrupt_frame *f) {
    int flags = (int)ARG2;
    char path[PATH_MAX];
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    int access = flags & O_ACCMODE;
    if (access == 3) return -EINVAL;
    struct open_file *file = new_file(FILE_DISK, flags & (O_ACCMODE | O_APPEND | O_NONBLOCK));
    if (file == NULL) return -ENOMEM;
again:
    error = 0;
    bool exists = vfs_find(path, &file->node);
    if (exists && (flags & O_CREAT) && (flags & O_EXCL)) error = -EEXIST;
    else if (!exists && !(flags & O_CREAT)) error = path_error(path);
    else if (!exists && (error = may_change_entry(path, NULL)) != 0) {
        /* may not make files in that directory */
    } else if (!exists) {
        if (vfs_create(path, false, &file->node)) {
            give_to_caller(&file->node, ARG3);  /* the mode argument, less the umask */
        } else {
            error = path_error(path);
            if (error == -ENOENT && vfs_find(path, &file->node)) {
                /* Another program made it just now. */
                if (!(flags & O_EXCL)) goto again;
                error = -EEXIST;
            } else if (error == -ENOENT) {
                char parent[PATH_MAX];
                struct vfs_node dir;
                parent_of(path, parent);
                if (vfs_find(parent, &dir)) error = -EROFS;   /* the directory is there */
            }
        }
    } else if (!perm_may(&file->node, (access != O_WRONLY ? PERM_READ : 0) |
                                      (access != O_RDONLY || (flags & O_TRUNC) ? PERM_WRITE : 0))) {
        error = -EACCES;                        /* its mode does not allow it (item 71) */
    } else if (devfs_is_sound(&file->node, access != O_RDONLY) && perm_denied(DENY_SOUND)) {
        error = -EACCES;
    } else if (file->node.is_directory) {
        if (access != O_RDONLY) error = -EISDIR;
        file->kind = FILE_DIR;
    } else if (flags & O_DIRECTORY) {
        error = -ENOTDIR;
    } else if ((flags & O_TRUNC) && access != O_RDONLY && file->node.size > 0 &&
               !vfs_truncate(&file->node)) {
        error = -EROFS;
    }
    if (error) {
        kfree(file);
        return error;
    }
    vfs_hold(&file->node);                      /* no unmount while it is open */
    int64_t fd = install_file(file, flags & O_CLOEXEC);
    if (fd < 0) {
        vfs_release(&file->node);
        kfree(file);
    }
    return fd;
}

/* shm_open(name, flags, mode): a shared memory object, by name. mmap it
   with MAP_SHARED; ftruncate sets its size. The mode counts as a file's does. */
static int64_t sys_shm_open(struct interrupt_frame *f) {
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
    return install(file, true);                 /* POSIX: FD_CLOEXEC is set */
}

static int64_t sys_shm_unlink(struct interrupt_frame *f) {
    char name[64];
    int64_t error = copy_string_from_user(name, ARG1, sizeof(name));
    if (error < 0) return error == -ENAMETOOLONG ? -EINVAL : error;
    return shm_unlink_name(name);
}

/* Let go of one open file: when its last descriptor goes, close it (a
   socket or pipe end) and free it. */
static void drop_file(void *file) {
    free_file(file);
}

static void free_file(struct open_file *f) {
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
    if (f->kind == FILE_UNIX) unix_close(f->unix_socket, drop_file);
    if (f->kind == FILE_DISK || f->kind == FILE_DIR) vfs_release(&f->node);
    kfree(f);
}

static int64_t close_fd(uint64_t fd) {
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

static int64_t sys_close(struct interrupt_frame *f) {
    return close_fd(ARG1);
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

/* ---- Seeking, stat, directories ----------------------------------------------- */

static int64_t sys_lseek(struct interrupt_frame *f) {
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
    if (base + offset < 0) return -EINVAL;
    file->offset = (uint64_t)(base + offset);
    return (int64_t)file->offset;
}

static void fill_stat(struct stat *st, const struct vfs_node *n) {
    memset(st, 0, sizeof(*st));
    uint32_t type = vfs_is_link(n) ? S_IFLNK : n->is_directory ? S_IFDIR : S_IFREG;
    uint32_t perms = n->mode & 07777;
    if (perms == 0 && n->ops->setattr == NULL) perms = n->is_directory ? 0755 : 0644;
    st->st_mode = type | perms;
    st->st_uid = n->uid;
    st->st_gid = n->gid;
    st->st_dev = ((uint64_t)n->ops >> 4) & 0xFFFF;          /* one number per file system */
    st->st_ino = n->id;
    st->st_nlink = n->links ? n->links : 1;
    st->st_size = (int64_t)n->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((n->size + 511) / 512);
    st->st_atime = st->st_mtime = st->st_ctime = n->mtime;
}

static int64_t stat_path(uint64_t path_address, uint64_t info, bool follow) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(path_address, path);
    if (error) return error;
    if (!(follow ? vfs_find(path, &n) : vfs_find_link(path, &n))) return path_error(path);
    struct stat st;
    fill_stat(&st, &n);
    return copy_to_user(info, &st, sizeof(st)) ? 0 : -EFAULT;
}

static int64_t sys_stat(struct interrupt_frame *f) {
    return stat_path(ARG1, ARG2, true);
}

static int64_t sys_lstat(struct interrupt_frame *f) {
    return stat_path(ARG1, ARG2, false);
}

static int64_t sys_fstat(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    struct stat st;
    if (file->kind == FILE_DISK || file->kind == FILE_DIR) {
        fill_stat(&st, &file->node);
    } else {
        memset(&st, 0, sizeof(st));
        st.st_nlink = 1;
        st.st_blksize = 4096;
        if (file->kind == FILE_SHM) {
            st.st_mode = S_IFREG | 0600;
            st.st_size = mem_object_size(file->object);
        } else if (file->kind == FILE_PIPE_READ || file->kind == FILE_PIPE_WRITE) st.st_mode = S_IFIFO | 0600;
        else if (file->kind == FILE_SOCKET || file->kind == FILE_UNIX) st.st_mode = S_IFSOCK | 0777;
        else if (file->kind == FILE_EVENT) st.st_mode = 0600;      /* no type, as on Linux */
        else st.st_mode = S_IFCHR | 0620;      /* a terminal */
    }
    return copy_to_user(ARG2, &st, sizeof(st)) ? 0 : -EFAULT;
}

static int64_t sys_access(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    if (ARG2 & ~(uint64_t)(R_OK | W_OK | X_OK)) return -EINVAL;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &n)) return path_error(path);
    /* By the real ids, as POSIX says: a set-user-id program asks whether
       the user who started it could. (Root may read and write anything.) */
    int mask = (ARG2 & R_OK ? PERM_READ : 0) | (ARG2 & W_OK ? PERM_WRITE : 0) |
               (ARG2 & X_OK ? PERM_EXEC : 0);
    return perm_may_real(&n, mask) ? 0 : -EACCES;
}

/* getdents: fill a buffer with directory entries, from the next one on. */
struct dirent_fill {
    uint64_t skip, seen;
    uint8_t *out;
    size_t size, used;
    bool full;
};

static bool fill_dirent(const struct vfs_node *entry, void *context) {
    struct dirent_fill *d = context;
    if (d->seen++ < d->skip) return true;
    size_t name = strlen(entry->name);
    size_t reclen = (sizeof(struct inos_dirent) + name + 1 + 7) & ~7ul;
    if (d->used + reclen > d->size) {
        d->full = true;
        d->seen--;
        return false;                           /* the rest next time */
    }
    struct inos_dirent *e = (struct inos_dirent *)(d->out + d->used);
    memset(e, 0, reclen);
    e->d_ino = entry->id;
    e->d_off = (int64_t)d->seen;
    e->d_reclen = (uint16_t)reclen;
    e->d_type = vfs_is_link(entry) ? DT_LNK : entry->is_directory ? DT_DIR : DT_REG;
    memcpy(e->d_name, entry->name, name + 1);
    d->used += reclen;
    return true;
}

static int64_t sys_getdents(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    uint64_t size = ARG3;
    if (file == NULL) return -EBADF;
    if (file->kind != FILE_DIR) return -ENOTDIR;
    if (size > IO_MAX) size = IO_MAX;
    if (!user_buffer_ok(ARG2, size, true)) return -EFAULT;
    uint8_t *buffer = kmalloc(size ? size : 1);
    if (buffer == NULL) return -ENOMEM;
    struct dirent_fill d = { file->offset, 0, buffer, size, 0, false };
    vfs_list_node(&file->node, fill_dirent, &d);
    int64_t result = (int64_t)d.used;
    if (d.used == 0 && d.full) result = -EINVAL;           /* not even one fits */
    else if (d.used > 0 && !copy_to_user(ARG2, buffer, d.used)) result = -EFAULT;
    else file->offset = d.seen;
    kfree(buffer);
    return result;
}

/* ---- dup, pipe, fcntl --------------------------------------------------------- */

/* Put open file f in slot fd too: one more user of it. */
static void share_file(struct open_file *f, struct thread *t, int fd) {
    __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
    t->files[fd] = f;
}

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

static int64_t sys_dup(struct interrupt_frame *f) {
    return dup_from(ARG1, 0, false);
}

/* dup2(fd, to): make `to` the same open file as `fd`, closing what was there. */
static int64_t sys_dup2(struct interrupt_frame *f) {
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

/* Give the process descriptors for both files, and write the two numbers
   at fds_address. On an error neither file is left. */
static int64_t install_pair(uint64_t fds_address, struct open_file *a, struct open_file *b, bool cloexec) {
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

/* openpty(fds): a new pseudo-terminal: fds[0] is its master, for whoever
   shows it, and fds[1] its slave, for the programs that run on it. */
static int64_t sys_openpty(struct interrupt_frame *f) {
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
    case FILE_DISK:
    case FILE_DIR:
    case FILE_SHM:        break;
    }
    return (can_read(f) ? POLLIN : 0) | (can_write(f) ? POLLOUT : 0);   /* never wait */
}

static int64_t sys_poll(struct interrupt_frame *f) {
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

static int64_t sys_pipe(struct interrupt_frame *f) {
    return make_pipe(ARG1, 0);
}

static int64_t sys_pipe2(struct interrupt_frame *f) {
    return make_pipe(ARG1, (int)ARG2);
}

static int64_t sys_fcntl(struct interrupt_frame *f) {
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

static int64_t sys_ftruncate(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (file->kind == FILE_SHM) return can_write(file) ? mem_object_resize(file->object, ARG2) : -EINVAL;
    if (file->kind != FILE_DISK || !can_write(file)) return -EINVAL;
    if (ARG2 == file->node.size) return 0;
    /* The file systems can only empty a file for now. */
    if (ARG2 != 0) return -ENOTSUP;
    return vfs_truncate(&file->node) ? 0 : -EIO;
}

/* ---- Names: mkdir, rmdir, unlink, rename, links, chdir --------------------- */

static int64_t sys_mkdir(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (vfs_find_link(path, &n)) return -EEXIST;
    if ((error = may_change_entry(path, NULL)) != 0) return error;
    if (vfs_create(path, true, &n)) {
        give_to_caller(&n, ARG2);
        return 0;
    }
    error = path_error(path);
    return error == -ENOENT && vfs_find(path, &n) ? -EEXIST : error;
}

static bool count_entry(const struct vfs_node *entry, void *context) {
    if (strcmp(entry->name, ".") != 0 && strcmp(entry->name, "..") != 0) (*(int *)context)++;
    return true;
}

static int64_t sys_rmdir(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find_link(path, &n)) return path_error(path);
    if (!n.is_directory) return -ENOTDIR;
    if (strcmp(path, "/") == 0) return -EBUSY;
    if ((error = may_change_entry(path, &n)) != 0) return error;
    int entries = 0;
    vfs_list_node(&n, count_entry, &entries);
    if (entries > 0) return -ENOTEMPTY;
    return vfs_remove(path) ? 0 : -EBUSY;      /* a mount point, or read-only */
}

static int64_t sys_unlink(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find_link(path, &n)) return path_error(path);
    if (n.is_directory) return -EISDIR;         /* rmdir is for directories */
    if ((error = may_change_entry(path, &n)) != 0) return error;
    return vfs_remove(path) ? 0 : -EROFS;
}

static int64_t sys_rename(struct interrupt_frame *f) {
    char from[PATH_MAX], to[PATH_MAX];
    struct vfs_node a, b;
    int64_t error = user_path(ARG1, from);
    if (!error) error = user_path(ARG2, to);
    if (error) return error;
    if (!vfs_find_link(from, &a)) return path_error(from);
    if (strcmp(from, to) == 0) return 0;
    if ((error = may_change_entry(from, &a)) != 0) return error;
    bool replacing = vfs_find_link(to, &b);
    if ((error = may_change_entry(to, replacing ? &b : NULL)) != 0) return error;
    /* POSIX: an existing `to` is replaced, if it is the same kind of thing. */
    if (replacing) {
        if (b.is_directory && !a.is_directory) return -EISDIR;
        if (!b.is_directory && a.is_directory) return -ENOTDIR;
        if (b.is_directory) {
            int entries = 0;
            vfs_list_node(&b, count_entry, &entries);
            if (entries > 0) return -ENOTEMPTY;
        }
        if (!vfs_remove(to)) return -EBUSY;
    }
    if (vfs_rename(from, to)) return 0;
    char parent[PATH_MAX];
    parent_of(to, parent);
    return vfs_find(parent, &b) ? -EXDEV : path_error(to);   /* there: another file system */
}

static int64_t sys_link(struct interrupt_frame *f) {
    char from[PATH_MAX], to[PATH_MAX];
    struct vfs_node a, b;
    int64_t error = user_path(ARG1, from);
    if (!error) error = user_path(ARG2, to);
    if (error) return error;
    if (!vfs_find(from, &a)) return path_error(from);
    if (a.is_directory) return -EPERM;
    if (vfs_find_link(to, &b)) return -EEXIST;
    if ((error = may_change_entry(to, NULL)) != 0) return error;
    return vfs_link(from, to) ? 0 : -EXDEV;    /* another file system (or FAT: no links) */
}

static int64_t sys_symlink(struct interrupt_frame *f) {
    char target[PATH_MAX], path[PATH_MAX];
    struct vfs_node n;
    int64_t error = copy_string_from_user(target, ARG1, sizeof(target));
    if (!error) error = user_path(ARG2, path);
    if (error) return error;
    if (vfs_find_link(path, &n)) return -EEXIST;
    if ((error = may_change_entry(path, NULL)) != 0) return error;
    if (vfs_symlink(target, path)) {
        if (vfs_find_link(path, &n)) give_to_caller(&n, 0777);
        return 0;
    }
    error = path_error(path);
    return error == -ENOENT ? -EPERM : error;   /* the file system has no links (FAT) */
}

static int64_t sys_readlink(struct interrupt_frame *f) {
    char path[PATH_MAX], target[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find_link(path, &n)) return path_error(path);
    if (!vfs_is_link(&n)) return -EINVAL;
    int64_t length = vfs_readlink(path, target, sizeof(target));
    if (length < 0) return -EIO;
    if ((uint64_t)length > ARG3) length = (int64_t)ARG3;    /* cut short, without a '\0' */
    return copy_to_user(ARG2, target, (uint64_t)length) ? length : -EFAULT;
}

static int64_t sys_chdir(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &n)) return path_error(path);
    if (!n.is_directory) return -ENOTDIR;
    if (!perm_may(&n, PERM_EXEC)) return -EACCES;
    memcpy(process_current()->cwd, path, strlen(path) + 1);
    return 0;
}

/* The same for a pseudo-terminal, from either end. */
static int64_t pty_ioctl(struct pty *pty, uint64_t request, uint64_t arg) {
    struct thread *p = process_current();
    struct termios t;
    struct winsize size;
    switch (request) {
    case TCGETS:
        pty_get_settings(pty, &t);
        return copy_to_user(arg, &t, sizeof(t)) ? 0 : -EFAULT;
    case TCSETS: case TCSETSW: case TCSETSF:
        if (!copy_from_user(&t, arg, sizeof(t))) return -EFAULT;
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
        pty_set_group(pty, p->group);
        return 0;
    default:
        return -ENOTTY;
    }
}

/* ioctl(fd, request, arg): a terminal's settings and size. The text
   console's lines are always edited by the kernel: tcsetattr can only stop
   it showing them (for a password). */
static int64_t sys_ioctl(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (is_pty(file)) return pty_ioctl(file->pty, ARG2, ARG3);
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

/* ---- chmod, chown (item 71) ----------------------------------------------- */

/* Only the owner (or CAP_FILES) may change a file's mode. A user without
   that may not give a file a group they are not in with the set-group-id
   bit (POSIX: it is silently dropped). */
static int64_t change_mode(struct vfs_node *n, uint64_t mode) {
    if (!perm_owns(n)) return -EPERM;
    struct thread *p = process_current();
    if (p && !caps_have(CAP_FILES) && n->gid != p->egid) mode &= ~(uint64_t)PERM_SETGID;
    return vfs_setattr(n, (uint16_t)(mode & 07777), n->uid, n->gid) ? 0 :
           n->ops->setattr ? -EROFS : -EPERM;
}

/* Only CAP_FILES may give a file away; its owner may change its group to their
   own group. A change of owner or group drops set-user-id and set-group-id,
   so a file cannot become someone else's program that runs as them. */
static int64_t change_owner(struct vfs_node *n, uint64_t uid_arg, uint64_t gid_arg) {
    struct thread *p = process_current();
    uint32_t uid = uid_arg == (uint64_t)-1 || (uint32_t)uid_arg == UINT32_MAX ? n->uid : (uint32_t)uid_arg;
    uint32_t gid = gid_arg == (uint64_t)-1 || (uint32_t)gid_arg == UINT32_MAX ? n->gid : (uint32_t)gid_arg;
    if (!perm_owns(n)) return -EPERM;
    if (p && !caps_have(CAP_FILES) && (uid != n->uid || (gid != n->gid && gid != p->egid))) return -EPERM;
    uint16_t mode = n->mode & 07777;
    if (uid != n->uid || gid != n->gid) mode &= (uint16_t)~(PERM_SETUID | PERM_SETGID);
    return vfs_setattr(n, mode, uid, gid) ? 0 : n->ops->setattr ? -EROFS : -EPERM;
}

static int64_t sys_chmod(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &n)) return path_error(path);
    return change_mode(&n, ARG2);
}

static int64_t sys_chown(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &n)) return path_error(path);
    return change_owner(&n, ARG2, ARG3);
}

/* The node behind descriptor fd, for fchmod and fchown. */
static struct vfs_node *file_node(uint64_t fd) {
    struct open_file *file = get_file(fd);
    if (file == NULL || (file->kind != FILE_DISK && file->kind != FILE_DIR)) return NULL;
    return &file->node;
}

static int64_t sys_fchmod(struct interrupt_frame *f) {
    struct vfs_node *n = file_node(ARG1);
    return n ? change_mode(n, ARG2) : -EBADF;
}

static int64_t sys_fchown(struct interrupt_frame *f) {
    struct vfs_node *n = file_node(ARG1);
    return n ? change_owner(n, ARG2, ARG3) : -EBADF;
}

static int64_t sys_getcwd(struct interrupt_frame *f) {
    const char *cwd = process_current()->cwd;
    uint64_t length = strlen(cwd) + 1;
    if (length > ARG2) return -ERANGE;
    return copy_to_user(ARG1, cwd, length) ? (int64_t)length : -EFAULT;
}

static int64_t sys_umask(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint32_t old = t->umask;
    t->umask = ARG1 & 0777;
    return old;
}

static int64_t sys_sync(struct interrupt_frame *f) {
    (void)f;
    storage_sync();                 /* the block cache writes back: until now some of it waited */
    return 0;
}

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

/* ---- Sockets (step 51) ---------------------------------------------------------- */

/* Put `s` in the program's file table. Returns its number, or -errno (and
   closes it) if the table is full. */
static int64_t socket_fd(struct socket *s) {
    struct open_file *f = new_file(FILE_SOCKET, O_RDWR);
    if (f == NULL) {
        socket_close(s);
        return -ENOMEM;
    }
    f->socket = s;
    int64_t fd = install(f, false);
    if (fd < 0) socket_close(s);
    return fd;
}

/* The open file with number `fd`, or NULL if that is not a socket. */
static struct open_file *get_socket(uint64_t fd, int64_t *error) {
    struct open_file *f = get_file(fd);
    *error = f == NULL ? -EBADF : f->kind != FILE_SOCKET ? -ENOTSOCK : 0;
    return *error ? NULL : f;
}

static bool nonblocking(const struct open_file *f) {
    return __atomic_load_n(&f->flags, __ATOMIC_RELAXED) & O_NONBLOCK;
}

/* A program's struct net_address, and the kernel's form of it. */
int64_t net_address_from_user(uint64_t address, struct net_addr *out, uint16_t *port) {
    struct net_address a;
    if (!copy_from_user(&a, address, sizeof(a))) return -EFAULT;
    if (a.family != 0 && a.family != NET_IPV6) return -EAFNOSUPPORT;
    if (a.family == NET_IPV6) memcpy(out->bytes, a.ip6, 16);
    else *out = addr_v4(a.ip);
    *port = a.port;
    return 0;
}

static bool net_address_to_user(uint64_t address, struct net_addr from, uint16_t port) {
    struct net_address a = { .port = port };
    if (addr_is_v4(from)) {
        a.ip = addr_v4_of(from);
    } else {
        a.family = NET_IPV6;
        memcpy(a.ip6, from.bytes, 16);
    }
    return copy_to_user(address, &a, sizeof(a));
}

static int64_t sys_socket(struct interrupt_frame *f) {
    if (ARG1 != SOCKET_TCP && ARG1 != SOCKET_UDP) return -EINVAL;
    if (perm_denied(DENY_NETWORK)) return -EPERM;
    struct socket *s = socket_new((int)ARG1);
    return s == NULL ? -ENOMEM : socket_fd(s);
}

static int64_t sys_bind(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    return ARG2 > 65535 ? -EINVAL : socket_bind(file->socket, (uint16_t)ARG2);
}

static int64_t sys_listen(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    return file == NULL ? error : socket_listen(file->socket);
}

/* accept(fd, address): wait for a connection, and if `address` is not 0,
   say who it is from there. */
static int64_t sys_accept(struct interrupt_frame *f) {
    uint64_t address = ARG2;
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    if (free_fd(process_current()) < 0) return -EMFILE; /* no room for it: don't take it */
    /* Check where the address goes before taking a connection, so a bad
       pointer fails without using one up. */
    if (address != 0 && !net_address_to_user(address, addr_v4(0), 0)) return -EFAULT;
    struct socket *connection;
    error = socket_accept(file->socket, nonblocking(file), &connection);
    if (error) return error == -EINTR && file->timed ? -EINTR_TIMED : error;
    struct net_addr from;
    uint16_t port;
    socket_name(connection, true, &from, &port);
    int64_t new_fd = socket_fd(connection);
    if (new_fd >= 0 && address != 0 && !net_address_to_user(address, from, port)) {
        close_fd(new_fd);           /* we fail, so the program never learns new_fd */
        return -EFAULT;
    }
    return new_fd;
}

static int64_t sys_connect(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    struct net_addr to;
    uint16_t port;
    if (file == NULL) return error;
    error = net_address_from_user(ARG2, &to, &port);
    return error ? error : socket_connect(file->socket, to, port, nonblocking(file));
}

/* Send from the program's memory. A stream goes a page at a time: pages come
   from this CPU's own store, where a bigger buffer would have to be mapped,
   and unmapped on every CPU, for each call. */
static int64_t socket_write(const struct open_file *file, uint64_t data, uint64_t length,
                            struct net_addr to, uint16_t port) {
    if (length > PAGE_SIZE && !socket_is_stream(file->socket)) return -EMSGSIZE;
    size_t size = length < PAGE_SIZE ? (length ? length : 1) : PAGE_SIZE;
    void *page = kmalloc(size);
    if (page == NULL) return -ENOMEM;
    uint64_t done = 0;
    int64_t n;
    do {
        size_t part = length - done < size ? length - done : size;
        n = -EFAULT;
        if (!copy_from_user(page, data + done, part)) break;
        n = socket_send(file->socket, page, part, to, port, nonblocking(file), done + part < length);
        if (n > 0) done += n;
    } while (n == (int64_t)size && done < length);
    /* A bad address on the way: what waits for more need not wait any longer. */
    if (n == -EFAULT && done > 0) socket_send(file->socket, page, 0, to, port, true, false);
    kfree(page);
    return done > 0 ? (int64_t)done : n;
}

/* sendto(fd, data, length, address): UDP needs the address, unless it is
   connected. TCP does not look at it. */
static int64_t sys_sendto(struct interrupt_frame *f) {
    uint64_t data = ARG2, length = ARG3, address = ARG4;
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    struct net_addr to = addr_v4(0);
    uint16_t port = 0;
    if (file == NULL) return error;
    if (length > IO_MAX) return -EINVAL;
    if (address != 0) {
        error = net_address_from_user(address, &to, &port);
        if (error) return error;
    }
    return socket_write(file, data, length, to, port);
}

/* Receive into the kernel's own buffer, then copy out, as sys_read does
   for files. With `address`, say who sent it there. A page at a time, as
   socket_write. */
static int64_t socket_read(const struct open_file *file, uint64_t buffer, uint64_t length,
                           uint64_t address) {
    if (length > IO_MAX) length = IO_MAX;
    if (!user_buffer_ok(buffer, length, true)) return -EFAULT;
    size_t size = length < PAGE_SIZE ? (length ? length : 1) : PAGE_SIZE;
    void *page = kmalloc(size);
    if (page == NULL) return -ENOMEM;
    struct net_addr from = addr_v4(0);
    uint16_t port = 0;
    uint64_t done = 0;
    int64_t n;
    do {
        size_t part = length - done < size ? length - done : size;
        /* Once we have something, only take what else is there. */
        n = socket_receive(file->socket, page, part, &from, &port, done > 0 || nonblocking(file));
        if (n > 0 && !copy_to_user(buffer + done, page, n)) n = -EFAULT;
        if (n > 0) done += n;
    } while (n == (int64_t)size && done < length && socket_is_stream(file->socket));
    kfree(page);
    if (done > 0) n = done;
    else if (n == -EINTR && file->timed) n = -EINTR_TIMED;
    if (n >= 0 && address != 0 && !net_address_to_user(address, from, port)) n = -EFAULT;
    return n;
}

static int64_t sys_recvfrom(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    return file == NULL ? error : socket_read(file, ARG2, ARG3, ARG4);
}

static int64_t sys_socktimeout(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    if (ARG2 > 0xFFFFFFFF) return -EINVAL;      /* 49 days */
    socket_set_timeout(file->socket, ARG2);
    file->timed = ARG2 != 0;
    return 0;
}

/* setsockopt(fd, level, option, value, size): every value is an int. */
static int64_t sys_setsockopt(struct interrupt_frame *f) {
    int64_t error;
    int value;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    if (ARG5 != sizeof(value)) return -EINVAL;
    if (!copy_from_user(&value, ARG4, sizeof(value))) return -EFAULT;
    return socket_set_option(file->socket, (int)ARG2, (int)ARG3, value);
}

/* getsockopt(fd, level, option, value, size) */
static int64_t sys_getsockopt(struct interrupt_frame *f) {
    int64_t error;
    int value = 0;
    uint32_t size;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    if (!copy_from_user(&size, ARG5, sizeof(size))) return -EFAULT;
    if (size < sizeof(value)) return -EINVAL;
    error = socket_get_option(file->socket, (int)ARG2, (int)ARG3, &value);
    if (error) return error;
    size = sizeof(value);
    return copy_to_user(ARG4, &value, sizeof(value)) && copy_to_user(ARG5, &size, sizeof(size)) ? 0 : -EFAULT;
}

static int64_t sys_shutdown(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    return file == NULL ? error : socket_shutdown(file->socket, (int)ARG2);
}

static int64_t name_of(uint64_t fd, uint64_t address, bool other) {
    int64_t error;
    struct net_addr name;
    uint16_t port;
    struct open_file *file = get_socket(fd, &error);
    if (file == NULL) return error;
    error = socket_name(file->socket, other, &name, &port);
    if (error) return error;
    return net_address_to_user(address, name, port) ? 0 : -EFAULT;
}

static int64_t sys_getsockname(struct interrupt_frame *f) { return name_of(ARG1, ARG2, false); }
static int64_t sys_getpeername(struct interrupt_frame *f) { return name_of(ARG1, ARG2, true); }

/* ---- The display ------------------------------------------------------------- */

/* display_open(info): take the screen, keyboard and mouse. Needs CAP_DISPLAY:
   whoever has them sees every key and covers the whole screen. mmap the
   descriptor (MAP_SHARED) to draw, read it for input, close it to give
   them back. */
static int64_t sys_display_open(struct interrupt_frame *f) {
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
static int64_t sys_display_info(struct interrupt_frame *f) {
    struct display_info info;
    if (!is_display(ARG1)) return -EBADF;
    display_describe(&info);
    return copy_to_user(ARG2, &info, sizeof(info)) ? 0 : -EFAULT;
}

static int64_t sys_display_present(struct interrupt_frame *f) {
    if (!is_display(ARG1)) return -EBADF;
    display_present(small(ARG2), small(ARG3), small(ARG4), small(ARG5));
    return 0;
}

static int64_t sys_display_cursor(struct interrupt_frame *f) {
    if (!is_display(ARG1)) return -EBADF;
    display_cursor(small(ARG2), small(ARG3), ARG4 != 0);
    return 0;
}

static int64_t read_input_events(struct open_file *file, uint64_t buffer, uint64_t length) {
    struct input_event events[16];
    uint64_t count = length / sizeof(events[0]);
    if (count == 0) return -EINVAL;
    if (count > 16) count = 16;
    if (!user_buffer_ok(buffer, count * sizeof(events[0]), true)) return -EFAULT;
    int64_t n = display_read(events, (int)count, file->flags & O_NONBLOCK);
    if (n <= 0) return n;
    return copy_to_user(buffer, events, (uint64_t)n * sizeof(events[0])) ? n * (int64_t)sizeof(events[0]) : -EFAULT;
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

static int64_t sys_channel_listen(struct interrupt_frame *f) {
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

static int64_t sys_channel_connect(struct interrupt_frame *f) {
    char name[CHANNEL_NAME_MAX];
    int64_t error = channel_name(ARG1, name);
    if (error) return error;
    struct channel_peer me = caller();
    struct open_file *file = new_file(FILE_CHANNEL, O_RDWR);
    if (file == NULL) return -ENOMEM;
    error = channel_connect(name, &me, &file->channel);
    if (error) {
        kfree(file);
        return error;
    }
    file->side = 0;
    int64_t fd = install_file(file, true);
    if (fd < 0) free_file(file);
    return fd;
}

static int64_t sys_channel_accept(struct interrupt_frame *f) {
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
static int64_t sys_channel_send(struct interrupt_frame *f) {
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
static int64_t sys_channel_receive(struct interrupt_frame *f) {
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

static int64_t sys_channel_peer(struct interrupt_frame *f) {
    struct open_file *c = get_file(ARG1);
    if (c == NULL) return -EBADF;
    if (c->kind != FILE_CHANNEL) return -EINVAL;
    struct channel_peer peer;
    channel_get_peer(c->channel, c->side, &peer);
    return copy_to_user(ARG2, &peer, sizeof(peer)) ? 0 : -EFAULT;
}

/* ---- eventfd ------------------------------------------------------------------- */

static int64_t sys_eventfd(struct interrupt_frame *f) {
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

static int64_t event_read(struct open_file *file, uint64_t buffer, uint64_t length) {
    uint64_t value;
    if (length < sizeof(value)) return -EINVAL;
    if (!user_buffer_ok(buffer, sizeof(value), true)) return -EFAULT;
    int64_t error = eventfd_read(file->event, file->flags & O_NONBLOCK, &value);
    if (error) return error;
    return copy_to_user(buffer, &value, sizeof(value)) ? (int64_t)sizeof(value) : -EFAULT;
}

static int64_t event_write(struct open_file *file, uint64_t data, uint64_t length) {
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
static int64_t sys_socketpair(struct interrupt_frame *f) {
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

static int64_t sys_unix_socket(struct interrupt_frame *f) {
    int flags = (int)ARG1 & (SOCK_NONBLOCK | SOCK_CLOEXEC), type = (int)ARG1 & ~flags;
    struct unix_socket *s;
    int64_t error = unix_create(type, &s);
    return error ? error : unix_fd(s, flags);
}

/* unix_bind(fd, path): give it a name. The name is a path, and the rules for
   making a file there hold, but no file appears: the name is gone when the
   socket is closed, so none is ever left behind by a crash. */
static int64_t sys_unix_bind(struct interrupt_frame *f) {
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

static int64_t sys_unix_listen(struct interrupt_frame *f) {
    int64_t error;
    struct unix_socket *s = get_unix_socket(ARG1, &error);
    struct unix_peer me = unix_caller();
    return s == NULL ? error : unix_listen(s, (int)ARG2, &me);
}

static int64_t sys_unix_accept(struct interrupt_frame *f) {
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
static int64_t sys_unix_connect(struct interrupt_frame *f) {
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
static int64_t unix_write(struct open_file *file, uint64_t data, uint64_t length, int flags,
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
static int64_t unix_read(struct open_file *file, uint64_t buffer, uint64_t length, int flags,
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
static int64_t sys_unix_send(struct interrupt_frame *f) {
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
static int64_t sys_unix_receive(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    if (file->kind != FILE_UNIX) return -ENOTSOCK;
    if (ARG4 & ~(uint64_t)(MSG_DONTWAIT | MSG_PEEK)) return -EINVAL;
    return unix_read(file, ARG2, ARG3, (int)ARG4, ARG5);
}

static int64_t sys_unix_shutdown(struct interrupt_frame *f) {
    int64_t error;
    struct unix_socket *s = get_unix_socket(ARG1, &error);
    if (s == NULL) return error;
    if (ARG2 > SHUT_RDWR) return -EINVAL;
    return unix_shutdown(s, ARG2 != SHUT_WR, ARG2 != SHUT_RD);
}

static int64_t sys_unix_peer(struct interrupt_frame *f) {
    int64_t error;
    struct unix_socket *s = get_unix_socket(ARG1, &error);
    struct unix_peer peer;
    if (s == NULL) return error;
    if ((error = unix_get_peer(s, &peer)) != 0) return error;
    return copy_to_user(ARG2, &peer, sizeof(peer)) ? 0 : -EFAULT;
}

/* Two deliberately buggy system calls, for the exploit demo (step 39).
   Real kernels get bugs like these by accident: a pointer the kernel
   trusts, that a program has made point into its own memory. They are
   only built with `make DEMO_BUGS=1` (item 74): otherwise the numbers
   have no call behind them, and return -ENOSYS like any unused number. */
#ifdef INOS_DEMO_BUGS
static int64_t sys_buggy_peek(struct interrupt_frame *f) {
    return *(volatile int64_t *)ARG1;           /* bug: no copy_from_user */
}

static int64_t sys_buggy_call(struct interrupt_frame *f) {
    int64_t (*function)(void) = (int64_t (*)(void))ARG1;
    return function();                          /* bug: runs whatever it is given */
}
#endif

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

/* ---- The table ----------------------------------------------------------------- */

static int64_t sys_syscall_stats(struct interrupt_frame *f);

struct syscall_entry {
    syscall_fn fn;
    const char *name;
    enum call_restart restart;      /* after a signal, once it returned -EINTR */
};

#define CALL(nr, fn, name) [nr] = { fn, name, RESTART_NEVER }
/* A call that only returns -EINTR when it has done nothing yet, and so can
   be made again (SA_RESTART). One with a time limit returns -EINTR_TIMED. */
#define CALL_AGAIN(nr, fn, name) [nr] = { fn, name, RESTART_CALL }
/* One that waits for a signal, or that POSIX says a handler always ends. */
#define CALL_WAITS(nr, fn, name) [nr] = { fn, name, RESTART_NO_HANDLER }

static const struct syscall_entry table[SYS_COUNT] = {
    /* Files and directories */
    CALL_AGAIN(SYS_READ, sys_read, "read"),
    CALL_AGAIN(SYS_WRITE, sys_write, "write"),
    CALL(SYS_OPEN, sys_open, "open"),
    CALL(SYS_CLOSE, sys_close, "close"),
    CALL(SYS_LSEEK, sys_lseek, "lseek"),
    CALL(SYS_STAT, sys_stat, "stat"),
    CALL(SYS_FSTAT, sys_fstat, "fstat"),
    CALL(SYS_SHM_OPEN, sys_shm_open, "shm_open"),
    CALL(SYS_SHM_UNLINK, sys_shm_unlink, "shm_unlink"),
    CALL(SYS_LSTAT, sys_lstat, "lstat"),
    CALL(SYS_ACCESS, sys_access, "access"),
    CALL(SYS_DUP, sys_dup, "dup"),
    CALL(SYS_DUP2, sys_dup2, "dup2"),
    CALL(SYS_PIPE, sys_pipe, "pipe"),
    CALL(SYS_PIPE2, sys_pipe2, "pipe2"),
    CALL(SYS_GETDENTS, sys_getdents, "getdents"),
    CALL(SYS_MKDIR, sys_mkdir, "mkdir"),
    CALL(SYS_RMDIR, sys_rmdir, "rmdir"),
    CALL(SYS_UNLINK, sys_unlink, "unlink"),
    CALL(SYS_RENAME, sys_rename, "rename"),
    CALL(SYS_LINK, sys_link, "link"),
    CALL(SYS_SYMLINK, sys_symlink, "symlink"),
    CALL(SYS_READLINK, sys_readlink, "readlink"),
    CALL(SYS_CHDIR, sys_chdir, "chdir"),
    CALL(SYS_GETCWD, sys_getcwd, "getcwd"),
    CALL(SYS_UMASK, sys_umask, "umask"),
    CALL(SYS_IOCTL, sys_ioctl, "ioctl"),
    CALL(SYS_CHMOD, sys_chmod, "chmod"),
    CALL(SYS_FCHMOD, sys_fchmod, "fchmod"),
    CALL(SYS_CHOWN, sys_chown, "chown"),
    CALL(SYS_FCHOWN, sys_fchown, "fchown"),
    CALL(SYS_SYNC, sys_sync, "sync"),
    CALL(SYS_FCNTL, sys_fcntl, "fcntl"),
    CALL(SYS_FTRUNCATE, sys_ftruncate, "ftruncate"),
    CALL_WAITS(SYS_POLL, sys_poll, "poll"),
    CALL(SYS_STATVFS, sys_statvfs, "statvfs"),
    CALL(SYS_MOUNT, sys_mount, "mount"),
    CALL(SYS_UMOUNT, sys_umount, "umount"),
    /* Processes */
    CALL(SYS_EXIT, sys_exit, "exit"),
    CALL(SYS_FORK, sys_fork, "fork"),
    CALL(SYS_EXECVE, sys_execve, "execve"),
    CALL_AGAIN(SYS_WAITPID, sys_waitpid, "waitpid"),
    CALL(SYS_GETPID, sys_getpid, "getpid"),
    CALL(SYS_THREAD_SPAWN, sys_thread_spawn, "thread_spawn"),
    CALL(SYS_THREAD_EXIT, sys_thread_exit, "thread_exit"),
    CALL(SYS_GETTID, sys_gettid, "gettid"),
    CALL(SYS_SET_TLS, sys_set_tls, "set_tls"),
    CALL_AGAIN(SYS_FUTEX, sys_futex, "futex"),
    CALL(SYS_GETPPID, sys_getppid, "getppid"),
    CALL(SYS_KILL, sys_kill, "kill"),
    CALL(SYS_SCHED_YIELD, sys_sched_yield, "sched_yield"),
    CALL(SYS_NANOSLEEP, sys_nanosleep, "nanosleep"),
    CALL(SYS_GETPRIORITY, sys_getpriority, "getpriority"),
    CALL(SYS_SETPRIORITY, sys_setpriority, "setpriority"),
    CALL(SYS_GETRLIMIT, sys_getrlimit, "getrlimit"),
    CALL(SYS_SETRLIMIT, sys_setrlimit, "setrlimit"),
    CALL(SYS_SETSID, sys_setsid, "setsid"),
    CALL(SYS_GETSID, sys_getsid, "getsid"),
    CALL(SYS_SETPGID, sys_setpgid, "setpgid"),
    CALL(SYS_GETPGID, sys_getpgid, "getpgid"),
    CALL(SYS_SCHED_SETAFFINITY, sys_sched_setaffinity, "sched_setaffinity"),
    CALL(SYS_SCHED_GETAFFINITY, sys_sched_getaffinity, "sched_getaffinity"),
    CALL(SYS_GETCPU, sys_getcpu, "getcpu"),
    CALL(SYS_SCHED_SETATTR, sys_sched_setattr, "sched_setattr"),
    CALL(SYS_SCHED_GETATTR, sys_sched_getattr, "sched_getattr"),
    CALL(SYS_CPU_LIMIT, sys_cpu_limit, "cpu_limit"),
    /* Memory */
    CALL(SYS_MMAP, sys_mmap, "mmap"),
    CALL(SYS_MUNMAP, sys_munmap, "munmap"),
    CALL(SYS_MPROTECT, sys_mprotect, "mprotect"),
    CALL(SYS_BRK, sys_brk, "brk"),
    CALL(SYS_MLOCK, sys_mlock, "mlock"),
    CALL(SYS_MUNLOCK, sys_munlock, "munlock"),
    CALL(SYS_MSYNC, sys_msync, "msync"),
    CALL(SYS_MADVISE, sys_madvise, "madvise"),
    /* Signals (sigreturn is handled before the table: it rewrites the frame) */
    CALL(SYS_SIGACTION, sys_sigaction, "sigaction"),
    CALL(SYS_SIGPROCMASK, sys_sigprocmask, "sigprocmask"),
    CALL(SYS_SIGPENDING, sys_sigpending, "sigpending"),
    CALL_WAITS(SYS_SIGSUSPEND, sys_sigsuspend, "sigsuspend"),
    CALL(SYS_SIGALTSTACK, sys_sigaltstack, "sigaltstack"),
    CALL_WAITS(SYS_PAUSE, sys_pause, "pause"),
    CALL(SYS_ALARM, sys_alarm, "alarm"),
    /* Users */
    CALL(SYS_GETUID, sys_getuid, "getuid"),
    CALL(SYS_GETEUID, sys_geteuid, "geteuid"),
    CALL(SYS_GETGID, sys_getgid, "getgid"),
    CALL(SYS_GETEGID, sys_getegid, "getegid"),
    CALL(SYS_SETUID, sys_setuid, "setuid"),
    CALL(SYS_SETEUID, sys_seteuid, "seteuid"),
    CALL(SYS_SETGID, sys_setgid, "setgid"),
    CALL(SYS_SETEGID, sys_setegid, "setegid"),
    CALL(SYS_CAPABILITIES, sys_capabilities, "capabilities"),
    /* Time and the system */
    CALL(SYS_UNAME, sys_uname, "uname"),
    CALL(SYS_GETTIMEOFDAY, sys_gettimeofday, "gettimeofday"),
    CALL(SYS_CLOCK_GETTIME, sys_clock_gettime, "clock_gettime"),
    CALL(SYS_CLOCK_GETRES, sys_clock_getres, "clock_getres"),
    CALL(SYS_CLOCK_NANOSLEEP, sys_clock_nanosleep, "clock_nanosleep"),
    CALL(SYS_SYSINFO, sys_sysinfo, "sysinfo"),
    CALL(SYS_GETRANDOM, sys_getrandom, "getrandom"),
    CALL(SYS_REBOOT, sys_reboot, "reboot"),
    /* Networking */
    CALL(SYS_SOCKET, sys_socket, "socket"),
    CALL(SYS_BIND, sys_bind, "bind"),
    CALL(SYS_LISTEN, sys_listen, "listen"),
    CALL_AGAIN(SYS_ACCEPT, sys_accept, "accept"),
    CALL(SYS_CONNECT, sys_connect, "connect"),
    CALL_AGAIN(SYS_SENDTO, sys_sendto, "sendto"),
    CALL_AGAIN(SYS_RECVFROM, sys_recvfrom, "recvfrom"),
    CALL(SYS_SOCKTIMEOUT, sys_socktimeout, "socktimeout"),
    CALL(SYS_PING, sys_ping, "ping"),
    CALL(SYS_NET_RENEW, sys_net_renew, "net_renew"),
    CALL(SYS_SETSOCKOPT, sys_setsockopt, "setsockopt"),
    CALL(SYS_GETSOCKOPT, sys_getsockopt, "getsockopt"),
    CALL(SYS_SHUTDOWN, sys_shutdown, "shutdown"),
    CALL(SYS_GETSOCKNAME, sys_getsockname, "getsockname"),
    CALL(SYS_GETPEERNAME, sys_getpeername, "getpeername"),
    CALL(SYS_PING_ADDRESS, sys_ping_address, "ping_address"),
    CALL(SYS_NET_CONFIGURE, sys_net_configure, "net_configure"),
    /* inos's own */
    CALL(SYS_SPAWN, sys_spawn, "spawn"),
    CALL(SYS_DENY, sys_deny, "deny"),
    CALL(SYS_MODULE_LOAD, sys_module_load, "module_load"),
    CALL(SYS_MODULE_UNLOAD, sys_module_unload, "module_unload"),
    CALL(SYS_DISPLAY_OPEN, sys_display_open, "display_open"),
    CALL(SYS_DISPLAY_INFO, sys_display_info, "display_info"),
    CALL(SYS_DISPLAY_PRESENT, sys_display_present, "display_present"),
    CALL(SYS_DISPLAY_CURSOR, sys_display_cursor, "display_cursor"),
    CALL(SYS_CHANNEL_LISTEN, sys_channel_listen, "channel_listen"),
    CALL(SYS_CHANNEL_CONNECT, sys_channel_connect, "channel_connect"),
    CALL_AGAIN(SYS_CHANNEL_ACCEPT, sys_channel_accept, "channel_accept"),
    CALL_AGAIN(SYS_CHANNEL_SEND, sys_channel_send, "channel_send"),
    CALL_AGAIN(SYS_CHANNEL_RECEIVE, sys_channel_receive, "channel_receive"),
    CALL(SYS_CHANNEL_PEER, sys_channel_peer, "channel_peer"),
    CALL(SYS_OPENPTY, sys_openpty, "openpty"),
    CALL(SYS_EVENTFD, sys_eventfd, "eventfd"),
    CALL(SYS_SOCKETPAIR, sys_socketpair, "socketpair"),
    CALL(SYS_UNIX_SOCKET, sys_unix_socket, "unix_socket"),
    CALL(SYS_UNIX_BIND, sys_unix_bind, "unix_bind"),
    CALL(SYS_UNIX_LISTEN, sys_unix_listen, "unix_listen"),
    CALL_AGAIN(SYS_UNIX_ACCEPT, sys_unix_accept, "unix_accept"),
    CALL_AGAIN(SYS_UNIX_CONNECT, sys_unix_connect, "unix_connect"),
    CALL_AGAIN(SYS_UNIX_SEND, sys_unix_send, "unix_send"),
    CALL_AGAIN(SYS_UNIX_RECEIVE, sys_unix_receive, "unix_receive"),
    CALL(SYS_UNIX_SHUTDOWN, sys_unix_shutdown, "unix_shutdown"),
    CALL(SYS_UNIX_PEER, sys_unix_peer, "unix_peer"),
    CALL(SYS_VMSTAT, sys_vmstat, "vmstat"),
    CALL(SYS_SYSCALL_STATS, sys_syscall_stats, "syscall_stats"),
#ifdef INOS_DEMO_BUGS
    CALL(SYS_BUGGY_PEEK, sys_buggy_peek, "buggy_peek"),
    CALL(SYS_BUGGY_CALL, sys_buggy_call, "buggy_call"),
#endif
};

/* How often each call ran, failed, and how long it took: per CPU, so
   that counting needs no lock and no shared cache line. Each CPU only
   writes its own row, with interrupts off. */
static struct syscall_stat stats[MAX_CPUS][SYS_COUNT];

void syscall_get_stats(struct syscall_stat *out) {
    memset(out, 0, sizeof(struct syscall_stat) * SYS_COUNT);
    for (int c = 0; c < cpu_count; c++) {
        for (int n = 0; n < SYS_COUNT; n++) {
            out[n].calls += stats[c][n].calls;
            out[n].errors += stats[c][n].errors;
            out[n].tsc += stats[c][n].tsc;
        }
    }
}

const char *syscall_name(int number) {
    return number >= 0 && number < SYS_COUNT ? table[number].name : NULL;
}

void syscall_reset_stats(void) {
    memset(stats, 0, sizeof(stats));
}

static int64_t sys_syscall_stats(struct interrupt_frame *f) {
    static struct syscall_stat all[SYS_COUNT];  /* too big for the kernel stack */
    static struct lock lock;
    uint64_t count = ARG2 < SYS_COUNT ? ARG2 : SYS_COUNT;
    lock_acquire(&lock);
    syscall_get_stats(all);
    bool ok = copy_to_user(ARG1, all, count * sizeof(struct syscall_stat));
    lock_release(&lock);
    return ok ? (int64_t)count : -EFAULT;
}

/* Interrupts on while a system call runs (see syscall_dispatch). */
static bool irqs_in_syscalls = true;

void syscall_set_irqs(bool on) {
    irqs_in_syscalls = on;
}

bool syscall_irqs(void) {
    return irqs_in_syscalls;
}

/* Both ways in (int 0x80's interrupt gate, and the syscall instruction
   with IF in SFMASK) arrive here with interrupts off, the registers
   saved in `frame`. The call itself runs with interrupts ON: a long one
   (exec, a big read from the cache, fork) no longer holds off the timer,
   IPIs and devices on this CPU, and can be preempted like user code.
   That is safe because per-CPU data in the kernel is only touched with
   interrupts off (the PMM's and slabs' caches, thread_current), locks
   switch them off themselves, and a kill waits for the call's end
   (in_syscall). The parts here that use per-CPU state, the counters and
   the way back (syscall_iretq), run with interrupts off again. */
void syscall_dispatch(struct interrupt_frame *frame) {
    uint64_t number = frame->rax;
    if (number == SYS_SIGRETURN) {
        signal_return(frame);       /* every register as before the handler */
        signal_deliver(frame);      /* and the next signal, if one waits */
        /* After signal_deliver, which may have stopped us and let us go
           on another CPU: RCX and R11 came back too, so not sysret. */
        cpu_current()->syscall_iretq = 1;
        return;
    }
    int64_t result = -ENOSYS;
    enum call_restart restart = RESTART_NEVER;
    uint64_t start = tsc_now();
    if (number < SYS_COUNT) stats[cpu_current()->index][number].calls++;
    struct thread *me = thread_current();
    if (number < SYS_COUNT && table[number].fn) {
        __atomic_add_fetch(&me->in_syscall, 1, __ATOMIC_SEQ_CST);
        if (irqs_in_syscalls) __asm__ volatile ("sti" ::: "memory");
        if (__atomic_load_n(&me->reclaim_busy, __ATOMIC_SEQ_CST)) thread_reclaim_wait(me);   /* swap is taking pages */
        result = table[number].fn(frame);
        syscall_put_borrowed(me);   /* the files it used (get_file) */
        __asm__ volatile ("cli" ::: "memory");
        __atomic_sub_fetch(&me->in_syscall, 1, __ATOMIC_SEQ_CST);
        if (result == -EINTR) restart = table[number].restart;
        else if (result == -EINTR_TIMED) result = -EINTR;
    }
    me->sys_tsc += tsc_now() - start;   /* kernel time, for the time command */
    if (number < SYS_COUNT) {       /* perhaps on another CPU now: count it there */
        struct syscall_stat *s = &stats[cpu_current()->index][number];
        s->tsc += tsc_now() - start;
        if (result < 0 && result >= -ERRNO_MAX) s->errors++;
    }
    frame->rax = (uint64_t)result;  /* the stub's pops put this in the user's rax */
    /* Killed while it slept in here (a pipe, a wait)? End it now, on the
       way out, holding nothing. */
    int killed_by = thread_killed_by(me);
    if (killed_by && me->mutexes_held == 0) exit_program_signal(killed_by);
    thread_check_limits();          /* its CPU time: it may have to wait, or get a signal */
    signal_deliver_interrupted(frame, number, restart);     /* a handler to run first? */
    if (me->saved_mask_valid) {     /* sigsuspend, but no handler ran: the mask goes back */
        me->signal_mask = me->saved_mask;
        me->saved_mask_valid = false;
    }
}

/* ---- The syscall instruction ------------------------------------------- */

#define MSR_EFER   0xC0000080
#define MSR_STAR   0xC0000081           /* the selectors syscall and sysret load */
#define MSR_LSTAR  0xC0000082           /* where syscall jumps                   */
#define MSR_SFMASK 0xC0000084           /* RFLAGS bits syscall clears            */
#define EFER_SCE   (1u << 0)            /* System Call Extensions: allow syscall */

#define RFLAGS_TF  (1u << 8)
#define RFLAGS_IF  (1u << 9)
#define RFLAGS_DF  (1u << 10)
#define RFLAGS_NT  (1u << 14)
#define RFLAGS_AC  (1u << 18)

void syscall_entry(void);               /* syscall_entry.asm */

static uint64_t msr_read(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static void msr_write(uint32_t msr, uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

void syscall_init_cpu(void) {
    /* STAR bits 32-47: syscall loads CS from it and SS from it + 8 (0x08
       and 0x10). Bits 48-63: sysret loads SS from it + 8 and CS from it
       + 16: 0x18 and 0x20, our user data and code. That is why the GDT
       has user data before user code. The 3 is the privilege level: Intel
       CPUs (and QEMU's emulated one) put it in both selectors themselves,
       AMD CPUs only in CS. Without it a program would run with SS 0x18,
       and the iretq after its next interrupt would fault. */
    msr_write(MSR_STAR, ((uint64_t)((USER_DATA - 8) | 3) << 48) | ((uint64_t)KERNEL_CODE << 32));
    msr_write(MSR_LSTAR, (uint64_t)syscall_entry);
    /* Interrupts off, like int 0x80's interrupt gate; no single-stepping
       into the kernel; the direction flag clear for C; and AC clear, so
       SMAP is on from the first instruction. */
    msr_write(MSR_SFMASK, RFLAGS_IF | RFLAGS_TF | RFLAGS_DF | RFLAGS_NT | RFLAGS_AC);
    msr_write(MSR_EFER, msr_read(MSR_EFER) | EFER_SCE);
    cpu_on.syscall = true;                  /* every x86-64 CPU has it */
}
