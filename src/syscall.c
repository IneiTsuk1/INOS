#include <stdbool.h>
#include "syscall.h"
#include "gdt.h"
#include "thread.h"
#include "timer.h"
#include "vmm.h"
#include "user.h"
#include "vfs.h"
#include "heap.h"
#include "string.h"
#include "print.h"
#include "path.h"
#include "line.h"
#include "protect.h"
#include "pmm.h"
#include "memory.h"
#include "tlb.h"
#include "socket.h"
#include "wm.h"
#include "pipe.h"
#include "signal.h"
#include "mmap.h"
#include "process.h"

#define WRITE_MAX 4096              /* the most one write may print      */
#define IO_MAX    65536             /* the most one read or write may move */

/* What a file descriptor stands for. */
enum file_kind {
    FILE_DISK,                      /* a file on a disk, from open      */
    FILE_INPUT,                     /* standard input: a pipe or keys   */
    FILE_OUTPUT,                    /* standard output                  */
    FILE_ERRORS,                    /* standard error                   */
    FILE_SOCKET,                    /* a socket, from socket or accept (step 51) */
    FILE_WINDOW,                    /* a window on the desktop (step 56) */
    FILE_PIPE_READ,                 /* the reading end of a pipe        */
    FILE_PIPE_WRITE,                /* the writing end                  */
};

/* A file a program has opened. Its number is its slot in thread->files. */
struct open_file {
    enum file_kind kind;
    struct vfs_node node;           /* FILE_DISK only                    */
    struct socket *socket;          /* FILE_SOCKET only                  */
    struct window *window;          /* FILE_WINDOW only                  */
    struct pipe *pipe;              /* FILE_PIPE_READ and _WRITE only    */
    uint64_t offset;                /* where the next read or write goes */
    int mode;                       /* OPEN_READ, OPEN_WRITE or OPEN_APPEND */
    int refs;                       /* descriptors that share it (dup, spawn) */
};

/* A zeroed open file of this kind, with one user. */
static struct open_file *new_file(enum file_kind kind, int mode) {
    struct open_file *f = kmalloc(sizeof(*f));
    if (f == NULL) return NULL;
    memset(f, 0, sizeof(*f));
    f->kind = kind;
    f->mode = mode;
    f->refs = 1;
    return f;
}

bool syscall_open_standard(struct thread *t) {
    static const enum file_kind kinds[3] = { FILE_INPUT, FILE_OUTPUT, FILE_ERRORS };
    for (int fd = 0; fd < 3; fd++) {
        struct open_file *f = new_file(kinds[fd], fd == STDIN ? OPEN_READ : OPEN_WRITE);
        if (f == NULL) return false;             /* the reaper frees the others */
        t->files[fd] = f;
    }
    return true;
}

/* Is every byte from `address` to `address + length` user memory?
   Never trust a pointer from a user program: it could point into the
   kernel, or at nothing at all. With `writable`, the kernel is about to
   write there, so the pages must be writable too. */
static bool user_buffer_ok(uint64_t address, uint64_t length, bool writable) {
    if (address + length < address) return false;            /* wraps around */
    if (address + length > USER_SPACE_END) return false;     /* kernel half  */
    for (uint64_t page = address & ~0xFFFull; page < address + length; page += 0x1000) {
        /* Not there yet, but promised (demand paging)? Then map it now. */
        if (!vmm_is_user_page(page, writable) && !vm_populate(page, writable)) return false;
    }
    return true;
}

/* The only ways the kernel touches user memory (step 39). Each checks the
   pointer, then opens the SMAP window just for the copy. Anywhere else, a
   kernel bug that follows a user pointer faults at once. */
bool copy_from_user(void *to, uint64_t from, uint64_t length) {
    if (!user_buffer_ok(from, length, false)) return false;
    user_access_begin();
    memcpy(to, (const void *)from, length);
    user_access_end();
    return true;
}

bool copy_to_user(uint64_t to, const void *from, uint64_t length) {
    if (!user_buffer_ok(to, length, true)) return false;
    user_access_begin();
    memcpy((void *)to, from, length);
    user_access_end();
    return true;
}

/* Copy a '\0'-terminated string from a program into `out`, checking each
   page before touching it. False if it is not readable or too long. */
static bool copy_string_from_user(char *out, uint64_t address, size_t size) {
    for (size_t i = 0; i < size; i++) {
        uint64_t at = address + i;
        if ((i == 0 || (at & 0xFFF) == 0) && !user_buffer_ok(at, 1, false)) return false;
        user_access_begin();
        out[i] = *(const char *)at;
        user_access_end();
        if (out[i] == '\0') return true;
    }
    return false;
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

/* The open file with number `fd`, or NULL if there is none. */
static struct open_file *get_file(uint64_t fd) {
    if (fd >= MAX_FILES) return NULL;
    return thread_current()->files[fd];
}

/* The lowest free file number, or -1 if the program has too many open. */
static int free_fd(struct thread *t) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (t->files[i] == NULL) return i;
    }
    return -1;
}

static int64_t sys_write_file(uint64_t fd, uint64_t data, uint64_t length);

/* The old print call: the same as writing to standard output (which a
   spawned program may have as a pipe or a file). */
static int64_t sys_write(uint64_t text, uint64_t length) {
    if (length > WRITE_MAX) return -1;
    struct open_file *out = thread_current()->files[STDOUT];
    if (out && out->kind != FILE_OUTPUT) return sys_write_file(STDOUT, text, length);
    char *copy = copy_in(text, length);
    if (copy == NULL) return -1;
    print_bytes(copy, length, false);
    kfree(copy);
    return length;
}

/* Lines typed for a program's standard input, and how far it has read. */
static char typed[LINE_MAX + 1];
static size_t typed_length, typed_offset;

/* End the running program with `code`, telling whoever waits for it. */
__attribute__((noreturn)) void exit_program(int64_t code) {
    struct thread *t = thread_current();
    if (t->exit_code) *t->exit_code = code;
    if (t->prints_for == NULL) {                 /* started with "start": say so */
        kprintf("[kernel] thread %d exited with code %ld\n", t->id, code);
    }
    thread_exit();                               /* the idle thread frees its files */
}

/* Read standard input: from the pipe, or a line at a time from the
   keyboard, or nothing at all for a program running in the background. */
static int64_t read_input(char *buffer, uint64_t length) {
    struct thread *t = thread_current();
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
        enum line_result result = line_read("", line, NULL);
        t->reading_keyboard = false;
        if (result == LINE_CANCELLED) exit_program(130);   /* Ctrl+C */
        if (result == LINE_END) return 0;                   /* Ctrl+D */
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

static int64_t sys_open(uint64_t path_address, uint64_t mode) {
    char given[PATH_MAX], path[PATH_MAX];
    struct thread *t = thread_current();
    if (mode > OPEN_APPEND || !copy_string_from_user(given, path_address, sizeof(given)) ||
        !path_resolve(t->cwd, given, path)) {      /* relative to the program's cwd */
        return -1;
    }
    int fd = free_fd(t);
    if (fd < 0) return -1;                                   /* too many open */

    struct open_file *f = new_file(FILE_DISK, (int)mode);
    if (f == NULL) return -1;
    bool exists = vfs_find(path, &f->node);
    bool ok;
    if (mode == OPEN_READ) {
        ok = exists && !f->node.is_directory;
    } else if (!exists) {
        ok = vfs_create(path, false, &f->node);              /* make a new file */
    } else {
        ok = !f->node.is_directory &&
             (mode == OPEN_APPEND || vfs_truncate(&f->node));
    }
    if (!ok) {
        kfree(f);
        return -1;
    }
    f->mode = mode;
    f->offset = mode == OPEN_APPEND ? f->node.size : 0;
    t->files[fd] = f;
    return fd;
}

static int64_t socket_read(struct socket *s, uint64_t buffer, uint64_t length,
                           uint64_t address);

static int64_t sys_read(uint64_t fd, uint64_t buffer, uint64_t length) {
    struct open_file *f = get_file(fd);
    if (f != NULL && f->kind == FILE_SOCKET) {
        return socket_read(f->socket, buffer, length, 0);   /* step 51 */
    }
    if (f == NULL || f->mode != OPEN_READ) return -1;
    if (length > IO_MAX) length = IO_MAX;
    if (!user_buffer_ok(buffer, length, true)) return -1;
    if (f->kind == FILE_PIPE_READ) {
        char chunk[512];                        /* on the stack, as for keys */
        if (length > sizeof(chunk)) length = sizeof(chunk);
        int64_t n = pipe_read(f->pipe, chunk, length);
        if (n > 0 && !copy_to_user(buffer, chunk, n)) return -1;
        return n;
    }
    if (f->kind == FILE_INPUT) {
        /* On the stack, not kmalloc: Ctrl+C ends the program inside
           read_input, and a kmalloc'd buffer would never be freed. */
        char chunk[512];
        if (length > sizeof(chunk)) length = sizeof(chunk);   /* a short read is allowed */
        int64_t n = read_input(chunk, length);
        if (n > 0 && !copy_to_user(buffer, chunk, n)) return -1;
        return n;
    }
    /* Read into the kernel's own buffer, then copy it out: the disk driver
       must not write to user memory itself (SMAP would stop it). */
    void *data = kmalloc(length ? length : 1);
    if (data == NULL) return -1;
    int64_t n = vfs_read(&f->node, f->offset, data, length);
    if (n > 0 && !copy_to_user(buffer, data, n)) n = -1;
    kfree(data);
    if (n > 0) f->offset += n;
    return n;
}

static int64_t sys_write_file(uint64_t fd, uint64_t data, uint64_t length) {
    struct open_file *f = get_file(fd);
    if (f == NULL || (f->mode == OPEN_READ && f->kind != FILE_SOCKET)) return -1;
    if (length > IO_MAX) length = IO_MAX;
    char *copy = copy_in(data, length);
    if (copy == NULL) return -1;
    int64_t n = length;
    if (f->kind == FILE_SOCKET) {
        n = socket_send(f->socket, copy, length, 0, 0);     /* TCP only (step 51) */
    } else if (f->kind == FILE_OUTPUT || f->kind == FILE_ERRORS) {
        print_bytes(copy, length, f->kind == FILE_ERRORS);
    } else if (f->kind == FILE_PIPE_WRITE) {
        n = pipe_write(f->pipe, copy, length);
    } else {
        n = vfs_write(&f->node, f->offset, copy, length);
        if (n > 0) f->offset += n;
    }
    kfree(copy);
    return n;
}

/* Let go of one open file: when its last descriptor goes, close it (a
   socket, window or pipe end) and free it. */
static void free_file(struct open_file *f) {
    if (f == NULL || __atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
    if (f->kind == FILE_SOCKET) socket_close(f->socket);
    if (f->kind == FILE_WINDOW) wm_close(f->window);       /* never waits */
    if (f->kind == FILE_PIPE_READ || f->kind == FILE_PIPE_WRITE) {
        pipe_close(f->pipe, f->kind == FILE_PIPE_WRITE);
    }
    kfree(f);
}

/* ---- More file calls: seek, stat, directories, dup, pipe -------------------- */

/* seek(fd, offset, whence): move where the next read or write goes.
   whence 0: from the start, 1: from here, 2: from the end. */
static int64_t sys_seek(uint64_t fd, int64_t offset, uint64_t whence) {
    struct open_file *f = get_file(fd);
    if (f == NULL || f->kind != FILE_DISK || whence > 2) return -1;
    int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->offset : (int64_t)f->node.size;
    if (base + offset < 0) return -1;
    f->offset = (uint64_t)(base + offset);
    return (int64_t)f->offset;
}

static void fill_stat(struct file_stat *st, const struct vfs_node *n) {
    memset(st, 0, sizeof(*st));
    st->size = n->size;
    st->mode = n->mode;
    st->links = n->links;
    st->mtime = n->mtime;
    st->is_directory = n->is_directory;
}

/* stat(path, info): facts about a file, without opening it. */
static int64_t sys_stat(uint64_t path_address, uint64_t info) {
    char given[PATH_MAX], path[PATH_MAX];
    struct thread *t = thread_current();
    struct vfs_node n;
    if (!copy_string_from_user(given, path_address, sizeof(given)) ||
        !path_resolve(t->cwd, given, path) || !vfs_find(path, &n)) {
        return -1;
    }
    struct file_stat st;
    fill_stat(&st, &n);
    return copy_to_user(info, &st, sizeof(st)) ? 0 : -1;
}

/* fstat(fd, info): the same for an open file. */
static int64_t sys_fstat(uint64_t fd, uint64_t info) {
    struct open_file *f = get_file(fd);
    if (f == NULL) return -1;
    struct file_stat st;
    if (f->kind == FILE_DISK) {
        fill_stat(&st, &f->node);
    } else {
        memset(&st, 0, sizeof(st));
        st.is_pipe = f->kind == FILE_PIPE_READ || f->kind == FILE_PIPE_WRITE;
        st.is_terminal = f->kind == FILE_INPUT || f->kind == FILE_OUTPUT || f->kind == FILE_ERRORS;
    }
    return copy_to_user(info, &st, sizeof(st)) ? 0 : -1;
}

struct nth_entry {
    uint64_t wanted, seen;
    struct dir_entry *out;
    bool found;
};

static bool find_nth(const struct vfs_node *entry, void *context) {
    struct nth_entry *n = context;
    if (n->seen++ != n->wanted) return true;
    memset(n->out, 0, sizeof(*n->out));
    memcpy(n->out->name, entry->name, sizeof(n->out->name) - 1);
    n->out->is_directory = entry->is_directory;
    n->out->size = entry->size;
    n->found = true;
    return false;                               /* stop: we have it */
}

/* readdir(path, index, entry): the index-th entry of a directory. 1 if
   there is one, 0 after the last, -1 on error. */
static int64_t sys_readdir(uint64_t path_address, uint64_t index, uint64_t entry) {
    char given[PATH_MAX], path[PATH_MAX];
    struct thread *t = thread_current();
    struct vfs_node dir;
    if (!copy_string_from_user(given, path_address, sizeof(given)) ||
        !path_resolve(t->cwd, given, path) || !vfs_find(path, &dir) || !dir.is_directory) {
        return -1;
    }
    struct dir_entry e;
    struct nth_entry n = { index, 0, &e, false };
    vfs_list(path, find_nth, &n);
    if (!n.found) return 0;
    return copy_to_user(entry, &e, sizeof(e)) ? 1 : -1;
}

/* Put open file f in slot fd too: one more user of it. */
static void share_file(struct open_file *f, struct thread *t, int fd) {
    __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
    t->files[fd] = f;
}

/* dup(fd): another number for the same open file (the same offset). */
static int64_t sys_dup(uint64_t fd) {
    struct thread *t = thread_current();
    struct open_file *f = get_file(fd);
    int to = free_fd(t);
    if (f == NULL || to < 0) return -1;
    share_file(f, t, to);
    return to;
}

/* dup2(fd, to): make `to` the same open file as `fd`, closing what was there. */
static int64_t sys_dup2(uint64_t fd, uint64_t to) {
    struct thread *t = thread_current();
    struct open_file *f = get_file(fd);
    if (f == NULL || to >= MAX_FILES) return -1;
    if (fd == to) return (int64_t)to;
    struct open_file *old = t->files[to];
    share_file(f, t, (int)to);
    free_file(old);
    return (int64_t)to;
}

/* pipe(fds): fds[0] reads what fds[1] writes. */
static int64_t sys_pipe(uint64_t fds_address) {
    struct thread *t = thread_current();
    int r = free_fd(t);
    if (r < 0) return -1;
    t->files[r] = (struct open_file *)1;        /* hold the slot while we find another */
    int w = free_fd(t);
    t->files[r] = NULL;
    if (w < 0) return -1;
    struct pipe *p = pipe_create();
    struct open_file *fr = new_file(FILE_PIPE_READ, OPEN_READ);
    struct open_file *fw = new_file(FILE_PIPE_WRITE, OPEN_WRITE);
    int fds[2] = { r, w };
    if (p == NULL || fr == NULL || fw == NULL || !copy_to_user(fds_address, fds, sizeof(fds))) {
        kfree(fr);
        kfree(fw);
        kfree(p);
        return -1;
    }
    fr->pipe = fw->pipe = p;
    t->files[r] = fr;
    t->files[w] = fw;
    return 0;
}

/* Copy a path from a program and make it whole, from its working directory. */
static bool user_path(uint64_t address, char *path) {
    char given[PATH_MAX];
    return copy_string_from_user(given, address, sizeof(given)) &&
           path_resolve(thread_current()->cwd, given, path);
}

static int64_t sys_unlink(uint64_t path_address) {
    char path[PATH_MAX];
    return user_path(path_address, path) && vfs_remove(path) ? 0 : -1;
}

static int64_t sys_rename(uint64_t from_address, uint64_t to_address) {
    char from[PATH_MAX], to[PATH_MAX];
    return user_path(from_address, from) && user_path(to_address, to) &&
           vfs_rename(from, to) ? 0 : -1;
}

static int64_t sys_mkdir(uint64_t path_address) {
    char path[PATH_MAX];
    struct vfs_node n;
    return user_path(path_address, path) && vfs_create(path, true, &n) ? 0 : -1;
}

static int64_t sys_chdir(uint64_t path_address) {
    char path[PATH_MAX];
    struct vfs_node n;
    if (!user_path(path_address, path) || !vfs_find(path, &n) || !n.is_directory) return -1;
    memcpy(thread_current()->cwd, path, strlen(path) + 1);
    return 0;
}

static int64_t sys_getcwd(uint64_t buffer, uint64_t size) {
    const char *cwd = thread_current()->cwd;
    uint64_t length = strlen(cwd) + 1;
    if (length > size) return -1;
    return copy_to_user(buffer, cwd, length) ? (int64_t)length - 1 : -1;
}

/* For spawn (process.c): give the child descriptors 0-2. fds[i] is the
   parent's descriptor to pass on as the child's i; -1: the parent's own i.
   The child shares the parent's open file (and its offset), except for a
   pipe end: that gets an open file of its own, so the pipe counts one
   more end, and a reader sees end of file only when every writer, in
   every program, has closed it. */
bool syscall_inherit_files(struct thread *parent, struct thread *child, const int fds[3]) {
    for (int i = 0; i < 3; i++) {
        int from = fds[i] < 0 ? i : fds[i];
        struct open_file *f = from < MAX_FILES ? parent->files[from] : NULL;
        if (f == NULL) return false;
        free_file(child->files[i]);
        child->files[i] = NULL;
        if (f->kind == FILE_PIPE_READ || f->kind == FILE_PIPE_WRITE) {
            struct open_file *own = new_file(f->kind, f->mode);
            if (own == NULL) return false;
            own->pipe = f->pipe;
            pipe_add_end(f->pipe, f->kind == FILE_PIPE_WRITE);
            child->files[i] = own;
        } else {
            share_file(f, child, i);
        }
    }
    return true;
}

static int64_t sys_close(uint64_t fd) {
    struct open_file *f = get_file(fd);
    if (f == NULL) return -1;
    thread_current()->files[fd] = NULL;
    free_file(f);
    return 0;
}

void syscall_close_all(struct thread *t) {
    for (int i = 0; i < MAX_FILES; i++) {
        free_file(t->files[i]);
        t->files[i] = NULL;
    }
}

/* ---- Sockets (step 51) ---------------------------------------------------------- */

/* Put `s` in the program's file table. Returns its number, or -1 (and
   closes it) if the table is full. */
static int64_t socket_fd(struct socket *s) {
    struct thread *t = thread_current();
    int fd = free_fd(t);
    struct open_file *f = fd >= 0 ? new_file(FILE_SOCKET, OPEN_WRITE) : NULL;
    if (f == NULL) {
        socket_close(s);
        return -1;
    }
    f->kind = FILE_SOCKET;
    f->socket = s;
    t->files[fd] = f;
    return fd;
}

/* The socket with number `fd`, or NULL if that is not a socket. */
static struct socket *get_socket(uint64_t fd) {
    struct open_file *f = get_file(fd);
    return f != NULL && f->kind == FILE_SOCKET ? f->socket : NULL;
}

static int64_t sys_socket(uint64_t type) {
    struct socket *s = socket_new((int)type);
    return s == NULL ? -1 : socket_fd(s);
}

static int64_t sys_bind(uint64_t fd, uint64_t port) {
    struct socket *s = get_socket(fd);
    return s != NULL && port <= 65535 && socket_bind(s, (uint16_t)port) ? 0 : -1;
}

static int64_t sys_listen(uint64_t fd) {
    struct socket *s = get_socket(fd);
    return s != NULL && socket_listen(s) ? 0 : -1;
}

/* accept(fd, address): wait for a connection, and if `address` is not 0,
   say who it is from there. */
static int64_t sys_accept(uint64_t fd, uint64_t address) {
    struct socket *s = get_socket(fd);
    if (s == NULL) return -1;
    if (free_fd(thread_current()) < 0) return -1;     /* no room for it: don't take it */
    struct net_address from = { 0 };
    /* Check where the address goes before taking a connection, so a bad
       pointer fails without using one up. */
    if (address != 0 && !copy_to_user(address, &from, sizeof(from))) return -1;
    uint16_t port = 0;
    struct socket *connection = socket_accept(s, &from.ip, &port);
    if (connection == NULL) return -1;
    from.port = port;
    int64_t new_fd = socket_fd(connection);
    if (new_fd >= 0 && address != 0 && !copy_to_user(address, &from, sizeof(from))) {
        sys_close(new_fd);          /* we return -1, so the program never learns new_fd */
        return -1;
    }
    return new_fd;
}

static int64_t sys_connect(uint64_t fd, uint64_t address) {
    struct socket *s = get_socket(fd);
    struct net_address to;
    if (s == NULL || !copy_from_user(&to, address, sizeof(to))) return -1;
    return socket_connect(s, to.ip, to.port) ? 0 : -1;
}

/* sendto(fd, data, length, address): UDP needs the address, TCP not. */
static int64_t sys_sendto(uint64_t fd, uint64_t data, uint64_t length, uint64_t address) {
    struct socket *s = get_socket(fd);
    struct net_address to = { 0 };
    if (s == NULL || length > IO_MAX) return -1;
    if (address != 0 && !copy_from_user(&to, address, sizeof(to))) return -1;
    char *copy = copy_in(data, length);
    if (copy == NULL) return -1;
    int64_t n = socket_send(s, copy, length, to.ip, to.port);
    kfree(copy);
    return n;
}

/* Receive into the kernel's own buffer, then copy out, as sys_read does
   for files. With `address`, say who sent it there (UDP). */
static int64_t socket_read(struct socket *s, uint64_t buffer, uint64_t length,
                           uint64_t address) {
    if (length > IO_MAX) length = IO_MAX;
    if (!user_buffer_ok(buffer, length, true)) return -1;
    void *data = kmalloc(length ? length : 1);
    if (data == NULL) return -1;
    struct net_address from = { 0 };
    uint16_t port = 0;
    int64_t n = socket_receive(s, data, length, &from.ip, &port);
    from.port = port;
    if (n > 0 && !copy_to_user(buffer, data, n)) n = -1;
    if (n >= 0 && address != 0 && !copy_to_user(address, &from, sizeof(from))) n = -1;
    kfree(data);
    return n;
}

static int64_t sys_recvfrom(uint64_t fd, uint64_t buffer, uint64_t length, uint64_t address) {
    struct socket *s = get_socket(fd);
    return s == NULL ? -1 : socket_read(s, buffer, length, address);
}

static int64_t sys_timeout(uint64_t fd, uint64_t ms) {
    struct socket *s = get_socket(fd);
    if (s == NULL) return -1;
    socket_set_timeout(s, ms);
    return 0;
}

/* ---- Windows (step 56) ------------------------------------------------------ */

#define WINDOW_MAX_W 1024
#define WINDOW_MAX_H 700

/* window(width, height, title): open a window on the desktop, with a
   drawing area of width x height pixels. Its number works like a file's:
   close it, or end the program, and the window goes away. */
static int64_t sys_window(uint64_t width, uint64_t height, uint64_t title_address) {
    char title[32];
    if (!copy_string_from_user(title, title_address, sizeof(title))) return -1;
    if (width == 0 || height == 0 || width > WINDOW_MAX_W || height > WINDOW_MAX_H) return -1;
    struct thread *t = thread_current();
    int fd = free_fd(t);
    if (fd < 0) return -1;
    struct open_file *f = new_file(FILE_WINDOW, OPEN_WRITE);
    if (f == NULL) return -1;
    struct window *w = wm_open(title, -1, -1, (int)width, (int)height);
    if (w == NULL) {                /* no desktop, or no memory */
        kfree(f);
        return -1;
    }
    f->window = w;
    t->files[fd] = f;
    return fd;
}

/* The window with number `fd`, or NULL if that is not a window. */
static struct window *get_window(uint64_t fd) {
    struct open_file *f = get_file(fd);
    return f != NULL && f->kind == FILE_WINDOW ? f->window : NULL;
}

/* draw(window, pixels): copy a whole picture, width x height pixels of
   0x00RRGGBB, into the window, and show it. */
static int64_t sys_draw(uint64_t fd, uint64_t pixels) {
    struct window *w = get_window(fd);
    if (w == NULL) return -1;
    struct canvas *c = wm_canvas(w);
    if (!copy_from_user(c->pixels, pixels, (uint64_t)c->width * c->height * 4)) return -1;
    wm_show(w);
    return 0;
}

/* event(window, event, ms): wait up to `ms` milliseconds for the window's
   next event, and copy it to `event`. 1 if one came, 0 if not, -1 on error. */
static int64_t sys_event(uint64_t fd, uint64_t address, uint64_t ms) {
    struct window *w = get_window(fd);
    if (w == NULL) return -1;
    if (ms > 3600000) ms = 3600000;                         /* an hour at most: no overflow */
    uint64_t give_up = timer_ticks() + (ms + 9) / 10;      /* ticks are 10 ms */
    struct window_event e;
    for (;;) {
        if (wm_next_event(w, &e)) return copy_to_user(address, &e, sizeof(e)) ? 1 : -1;
        if (timer_ticks() >= give_up) return 0;
        /* As for sockets: a real kernel would sleep until an event comes.
           Looking every 10 ms is simpler, and costs little. */
        thread_sleep(10);
    }
}

/* Copy the value of exported variable `name` into `buffer`, or with an
   empty name, all of them as "NAME=value" lines. */
static int64_t sys_getenv(uint64_t name_address, uint64_t buffer, uint64_t size) {
    char name[64];
    if (!copy_string_from_user(name, name_address, sizeof(name))) return -1;
    const char *env = thread_current()->env;
    const char *value = env;
    size_t length = strlen(env);
    if (name[0]) {
        size_t n = strlen(name);
        value = NULL;
        for (const char *line = env; *line; ) {  /* look for "NAME=" at a line start */
            if (strncmp(line, name, n) == 0 && line[n] == '=') {
                value = line + n + 1;
                break;
            }
            while (*line && *line != '\n') line++;
            if (*line) line++;
        }
        if (value == NULL) return -1;
        length = 0;
        while (value[length] && value[length] != '\n') length++;
    }
    if (size == 0 || length + 1 > size) return -1;
    if (!copy_to_user(buffer, value, length) || !copy_to_user(buffer + length, "", 1)) return -1;
    return length;
}

static int64_t sys_args(uint64_t buffer, uint64_t size) {
    const char *args = thread_current()->args;
    uint64_t length = strlen(args);
    if (size == 0 || length + 1 > size || !copy_to_user(buffer, args, length + 1)) return -1;
    return length;
}

/* Two deliberately buggy system calls, for the exploit demo (step 39).
   Real kernels get bugs like these by accident: a pointer the kernel
   trusts, that a program has made point into its own memory. */
static int64_t sys_buggy_peek(uint64_t address) {
    return *(volatile int64_t *)address;        /* bug: no copy_from_user */
}

static int64_t sys_buggy_call(uint64_t address) {
    int64_t (*function)(void) = (int64_t (*)(void))address;
    return function();                          /* bug: runs whatever it is given */
}

/* memory(pages): grow or shrink the program's heap (step 44). */

/* The heap: pages come as the program touches them (mmap.c). */
static int64_t sys_memory(uint64_t pages) {
    return vm_set_heap(pages);
}

/* For mmap of a file: the disk file behind descriptor fd. */
bool syscall_file_node(int fd, struct vfs_node *node) {
    struct open_file *f = get_file((uint64_t)fd);
    if (f == NULL || f->kind != FILE_DISK) return false;
    *node = f->node;
    return true;
}

static int64_t sys_vmstat(uint64_t address) {
    struct vm_stats st;
    vm_stats(&st);
    return copy_to_user(address, &st, sizeof(st)) ? 0 : -1;
}

/* ---- Processes (spawn, wait, exec) -------------------------------------- */

static int64_t sys_spawn(uint64_t request_address) {
    struct spawn_request r;
    char path[PATH_MAX], args[ARGS_MAX];
    if (!copy_from_user(&r, request_address, sizeof(r))) return -1;
    if (!copy_string_from_user(path, r.path, sizeof(path))) return -1;
    if (r.args == 0) args[0] = '\0';
    else if (!copy_string_from_user(args, r.args, sizeof(args))) return -1;
    if (r.nice < -10 || r.nice > 10) return -1;
    return process_spawn(path, args, r.fds, r.nice);
}

static int64_t sys_wait(uint64_t id, uint64_t code_address) {
    int code = 0;
    if (code_address && !user_buffer_ok(code_address, sizeof(int), true)) return -1;
    int64_t found = process_wait((int64_t)id, &code);
    if (found >= 0 && code_address) copy_to_user(code_address, &code, sizeof(int));
    return found;
}

static int64_t sys_exec(uint64_t path_address, uint64_t args_address) {
    char path[PATH_MAX], args[ARGS_MAX];
    if (!copy_string_from_user(path, path_address, sizeof(path))) return -1;
    if (args_address == 0) args[0] = '\0';
    else if (!copy_string_from_user(args, args_address, sizeof(args))) return -1;
    process_exec(path, args);       /* returns only if it could not */
    return -1;
}

void syscall_dispatch(struct interrupt_frame *frame) {
    int64_t result = -1;            /* -1: unknown call or bad arguments */
    if (frame->rax == SYS_SIGRETURN) {
        signal_return(frame);       /* every register as before the handler */
        signal_deliver(frame);      /* and the next signal, if one waits */
        return;
    }
    switch (frame->rax) {
    case SYS_EXIT:
        exit_program((int64_t)frame->rdi);
    case SYS_WRITE:
        result = sys_write(frame->rdi, frame->rsi);
        break;
    case SYS_SLEEP:
        thread_sleep(frame->rdi);
        result = 0;
        break;
    case SYS_GETPID:
        result = thread_current()->id;
        break;
    case SYS_UPTIME:
        result = timer_ticks() * 10;
        break;
    case SYS_OPEN:
        result = sys_open(frame->rdi, frame->rsi);
        break;
    case SYS_READ:
        result = sys_read(frame->rdi, frame->rsi, frame->rdx);
        break;
    case SYS_WRITE_FILE:
        result = sys_write_file(frame->rdi, frame->rsi, frame->rdx);
        break;
    case SYS_CLOSE:
        result = sys_close(frame->rdi);
        break;
    case SYS_ARGS:
        result = sys_args(frame->rdi, frame->rsi);
        break;
    case SYS_GETENV:
        result = sys_getenv(frame->rdi, frame->rsi, frame->rdx);
        break;
    case SYS_BUGGY_PEEK:
        result = sys_buggy_peek(frame->rdi);
        break;
    case SYS_BUGGY_CALL:
        result = sys_buggy_call(frame->rdi);
        break;
    case SYS_MEMORY:
        result = sys_memory(frame->rdi);
        break;
    /* Sockets (step 51). A fourth argument comes in r10, as on Linux. */
    case SYS_SOCKET:
        result = sys_socket(frame->rdi);
        break;
    case SYS_BIND:
        result = sys_bind(frame->rdi, frame->rsi);
        break;
    case SYS_LISTEN:
        result = sys_listen(frame->rdi);
        break;
    case SYS_ACCEPT:
        result = sys_accept(frame->rdi, frame->rsi);
        break;
    case SYS_CONNECT:
        result = sys_connect(frame->rdi, frame->rsi);
        break;
    case SYS_SENDTO:
        result = sys_sendto(frame->rdi, frame->rsi, frame->rdx, frame->r10);
        break;
    case SYS_RECVFROM:
        result = sys_recvfrom(frame->rdi, frame->rsi, frame->rdx, frame->r10);
        break;
    case SYS_TIMEOUT:
        result = sys_timeout(frame->rdi, frame->rsi);
        break;
    case SYS_WINDOW:
        result = sys_window(frame->rdi, frame->rsi, frame->rdx);
        break;
    case SYS_DRAW:
        result = sys_draw(frame->rdi, frame->rsi);
        break;
    case SYS_NICE:
        result = ((int64_t)frame->rdi < -10 || (int64_t)frame->rdi > 10) ? -1
               : thread_set_nice(thread_current()->id, (int)(int64_t)frame->rdi) ? 0 : -1;
        break;
    case SYS_EVENT:
        result = sys_event(frame->rdi, frame->rsi, frame->rdx);
        break;
    /* Files and directories. */
    case SYS_SEEK:
        result = sys_seek(frame->rdi, (int64_t)frame->rsi, frame->rdx);
        break;
    case SYS_STAT:
        result = sys_stat(frame->rdi, frame->rsi);
        break;
    case SYS_FSTAT:
        result = sys_fstat(frame->rdi, frame->rsi);
        break;
    case SYS_READDIR:
        result = sys_readdir(frame->rdi, frame->rsi, frame->rdx);
        break;
    case SYS_DUP:
        result = sys_dup(frame->rdi);
        break;
    case SYS_DUP2:
        result = sys_dup2(frame->rdi, frame->rsi);
        break;
    case SYS_PIPE:
        result = sys_pipe(frame->rdi);
        break;
    case SYS_UNLINK:
        result = sys_unlink(frame->rdi);
        break;
    case SYS_MKDIR:
        result = sys_mkdir(frame->rdi);
        break;
    case SYS_RENAME:
        result = sys_rename(frame->rdi, frame->rsi);
        break;
    case SYS_CHDIR:
        result = sys_chdir(frame->rdi);
        break;
    case SYS_GETCWD:
        result = sys_getcwd(frame->rdi, frame->rsi);
        break;
    /* Processes. */
    case SYS_SPAWN:
        result = sys_spawn(frame->rdi);
        break;
    case SYS_WAIT:
        result = sys_wait(frame->rdi, frame->rsi);
        break;
    case SYS_EXEC:
        result = sys_exec(frame->rdi, frame->rsi);
        break;
    /* Memory mappings. */
    case SYS_MMAP:
        result = vm_mmap(frame->rdi, frame->rsi, frame->rdx, (int64_t)frame->r10);
        break;
    case SYS_MUNMAP:
        result = vm_munmap(frame->rdi, frame->rsi);
        break;
    case SYS_VMSTAT:
        result = sys_vmstat(frame->rdi);
        break;
    /* Signals. */
    case SYS_KILL:
        result = signal_kill(frame->rdi, frame->rsi);
        break;
    case SYS_SIGNAL:
        result = signal_set_handler(frame->rdi, frame->rsi, frame->rdx);
        break;
    }
    frame->rax = result;
    /* Killed while it slept in here (a pipe, a wait)? End it now, on the
       way out, holding nothing. */
    struct thread *me = thread_current();
    if (me->kill_pending && me->mutexes_held == 0) exit_program(130);
    signal_deliver(frame);          /* a handler to run first? */            /* the stub's pops put this in the user's rax */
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
       + 16, with RPL 3: 0x18 and 0x20, our user data and code. That is
       why the GDT has user data before user code. */
    msr_write(MSR_STAR, ((uint64_t)(USER_DATA - 8) << 48) | ((uint64_t)KERNEL_CODE << 32));
    msr_write(MSR_LSTAR, (uint64_t)syscall_entry);
    /* Interrupts off, like int 0x80's interrupt gate; no single-stepping
       into the kernel; the direction flag clear for C; and AC clear, so
       SMAP is on from the first instruction. */
    msr_write(MSR_SFMASK, RFLAGS_IF | RFLAGS_TF | RFLAGS_DF | RFLAGS_NT | RFLAGS_AC);
    msr_write(MSR_EFER, msr_read(MSR_EFER) | EFER_SCE);
}
