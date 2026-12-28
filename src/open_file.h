/* Open files, and the descriptors that stand for them. Shared by the files that
   implement system calls: the rest of the kernel uses syscall.h. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "vfs.h"
#include "inos/abi.h"

struct thread;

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
    FILE_AUDIO,                     /* a stream of sound (audio_open)   */
    FILE_DEVICES,                   /* tells when a device comes or goes */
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
    struct sound_stream *audio;     /* FILE_AUDIO only                  */
    bool timed;                     /* FILE_SOCKET: its reads give up after a time */
    uint64_t offset;                /* where the next read or write goes; a
                                       directory: the next entry's number;
                                       FILE_DEVICES: the last change it told */
    int flags;                      /* O_ACCMODE bits, O_APPEND, O_NONBLOCK */
    int refs;                       /* descriptors that share it          */
};

/* A descriptor slot taken while a call finishes making its file (pipe):
   not empty, but not a file yet. */
#define FILE_RESERVED ((struct open_file *)1)

static inline bool real_file(const struct open_file *f) {
    return f != NULL && f != FILE_RESERVED;
}

static inline bool can_read(const struct open_file *f) {
    return (f->flags & O_ACCMODE) != O_WRONLY;
}

static inline bool can_write(const struct open_file *f) {
    return (f->flags & O_ACCMODE) != O_RDONLY;
}

static inline bool is_pty(const struct open_file *f) {
    return f->kind == FILE_PTY_MASTER || f->kind == FILE_PTY_SLAVE;
}

/* A zeroed open file of this kind, with one user. NULL: no memory. */
struct open_file *new_file(enum file_kind kind, int flags);

/* The running process's open file with number `fd`, or NULL. It is borrowed:
   syscall_dispatch gives it back when the call ends (syscall_put_borrowed). */
struct open_file *get_file(uint64_t fd);

/* The lowest free descriptor (from `from` on), or -EMFILE. The caller holds
   files_lock, or only wants to know whether there is one. */
int free_fd(struct thread *t);
int free_fd_from(struct thread *t, int from);

/* Give `f` the process's lowest free descriptor. -EMFILE: f is still the caller's. */
int64_t install_file(struct open_file *f, bool cloexec);

/* Two at once, whose numbers the program wants at fds_address. After an error
   neither file is left. */
int64_t install_pair(uint64_t fds_address, struct open_file *a, struct open_file *b, bool cloexec);

/* Put `f` in slot `fd` too: one more user of it. The caller holds files_lock. */
void share_file(struct open_file *f, struct thread *t, int fd);

/* One user less; the last one closes it. drop_file is the same, for messages
   that carry files (channel.h, unixsock.h). */
void free_file(struct open_file *f);
void drop_file(void *file);
int64_t close_fd(uint64_t fd);

/* read and write for the kinds that have their own (sys_net.c, sys_ipc.c,
   sys_audio.c, sys_device.c). */
struct net_addr;
int64_t socket_read(const struct open_file *file, uint64_t buffer, uint64_t length, uint64_t address);
int64_t socket_write(const struct open_file *file, uint64_t data, uint64_t length, struct net_addr to,
                     uint16_t port);
int64_t event_read(struct open_file *file, uint64_t buffer, uint64_t length);
int64_t event_write(struct open_file *file, uint64_t data, uint64_t length);
int64_t unix_read(struct open_file *file, uint64_t buffer, uint64_t length, int flags, uint64_t fd_address);
int64_t unix_write(struct open_file *file, uint64_t data, uint64_t length, int flags, struct open_file *carried);
int64_t audio_read(struct open_file *file, uint64_t buffer, uint64_t length);
int64_t audio_write(struct open_file *file, uint64_t data, uint64_t length);
int64_t device_watch_read(struct open_file *file, uint64_t buffer, uint64_t length);
int64_t read_input_events(struct open_file *file, uint64_t buffer, uint64_t length);
