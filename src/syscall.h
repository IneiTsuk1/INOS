#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "idt.h"

/* System call numbers: a user program puts one in rax before the syscall
   instruction (or int 0x80, the older and slower way).
   Arguments go in rdi, rsi and rdx; the result comes back in rax.
   -1 means the call failed. */
#define SYS_EXIT        0   /* exit(code)                                */
#define SYS_WRITE       1   /* write(text, length): to the screen        */
#define SYS_SLEEP       2   /* sleep(milliseconds)                       */
#define SYS_GETPID      3   /* getpid() -> thread id                     */
#define SYS_UPTIME      4   /* uptime() -> milliseconds                  */
#define SYS_OPEN        5   /* open(path, mode) -> file number           */
#define SYS_READ        6   /* read(file, buffer, length) -> bytes read  */
#define SYS_WRITE_FILE  7   /* write_file(file, data, length) -> bytes   */
#define SYS_CLOSE       8   /* close(file)                               */
#define SYS_ARGS        9   /* args(buffer, size) -> length              */
#define SYS_GETENV     10   /* getenv(name, buffer, size) -> length      */
#define SYS_BUGGY_PEEK 11   /* demo only: a kernel bug that reads a pointer (step 39) */
#define SYS_BUGGY_CALL 12   /* demo only: a kernel bug that calls a pointer (step 39) */
#define SYS_MEMORY     13   /* memory(pages) -> address: resize the heap (step 44) */
/* Sockets (step 51). read, write_file and close work on them too. */
#define SYS_SOCKET     14   /* socket(type) -> file number               */
#define SYS_BIND       15   /* bind(socket, port)                        */
#define SYS_LISTEN     16   /* listen(socket)                            */
#define SYS_ACCEPT     17   /* accept(socket, address) -> file number    */
#define SYS_CONNECT    18   /* connect(socket, address)                  */
#define SYS_SENDTO     19   /* sendto(socket, data, length, address) -> bytes */
#define SYS_RECVFROM   20   /* recvfrom(socket, buffer, size, address) -> bytes */
#define SYS_TIMEOUT    21   /* timeout(socket, ms): how long reads wait  */

/* Windows on the desktop (step 56). */
#define SYS_WINDOW     22   /* window(width, height, title) -> file number */
#define SYS_DRAW       23   /* draw(window, pixels): show a whole new picture */
#define SYS_EVENT      24   /* event(window, event, ms) -> 1, or 0 if none came */
#define SYS_NICE       25   /* nice(value): this thread's priority, -10 to 10 */
/* Files and directories. */
#define SYS_SEEK       26   /* seek(file, offset, whence) -> new offset  */
#define SYS_STAT       27   /* stat(path, struct file_stat *)            */
#define SYS_FSTAT      28   /* fstat(file, struct file_stat *)           */
#define SYS_READDIR    29   /* readdir(path, index, struct dir_entry *) -> 1, or 0 at the end */
#define SYS_DUP        30   /* dup(file) -> new file number              */
#define SYS_DUP2       31   /* dup2(file, to) -> to                      */
#define SYS_PIPE       32   /* pipe(int fds[2])                          */
#define SYS_UNLINK     33   /* unlink(path): remove a file or empty directory */
#define SYS_MKDIR      34   /* mkdir(path)                               */
#define SYS_CHDIR      35   /* chdir(path)                               */
#define SYS_GETCWD     36   /* getcwd(buffer, size) -> length            */
/* Programs. */
#define SYS_SPAWN      37   /* spawn(struct spawn_request *) -> the child's id */
#define SYS_WAIT       38   /* wait(id or -1, int *code) -> the id that ended */
#define SYS_EXEC       39   /* exec(path, args): become another program  */
#define SYS_KILL       40   /* kill(id, signal)                          */
#define SYS_SIGNAL     41   /* signal(number, handler) -> the old handler */
#define SYS_SIGRETURN  42   /* the end of a signal handler (the library calls it) */
#define SYS_MMAP       43   /* mmap(address or 0, length, flags, file) -> address */
#define SYS_MUNMAP     44   /* munmap(address, length)                   */
#define SYS_VMSTAT     45   /* vmstat(struct vm_stats *)                 */
#define SYS_RENAME     46   /* rename(from, to)                          */

/* What stat and fstat fill in. */
struct file_stat {
    uint64_t size;
    uint32_t mode;                  /* type and permissions, as in ext2 */
    uint32_t links;
    uint32_t mtime;                 /* Unix time */
    uint8_t is_directory, is_pipe, is_terminal, unused;
};

/* One entry of a directory, for readdir. */
struct dir_entry {
    char name[64];
    uint64_t size;
    uint32_t is_directory;
    uint32_t unused;
};

/* What spawn starts: a program, its arguments, and its standard files:
   fds[i] is the parent's file to give the child as its file i, or -1 for
   the parent's own file i. */
struct spawn_request {
    uint64_t path;                  /* a user pointer to the program's path */
    uint64_t args;                  /* a user pointer to its arguments      */
    int32_t fds[3];
    int32_t nice;
};

/* An address and port, as programs pass them to the socket calls. */
struct net_address {
    uint32_t ip;                    /* 10.0.2.15 is 0x0A00020F            */
    uint16_t port;
    uint16_t unused;
};

/* The standard file descriptors every program starts with. */
#define STDIN  0
#define STDOUT 1
#define STDERR 2

/* Modes for SYS_OPEN. */
#define OPEN_READ   0       /* read an existing file                     */
#define OPEN_WRITE  1       /* write from the start: make it, or empty it */
#define OPEN_APPEND 2       /* write at the end: make it if needed       */

struct thread;

/* For spawn: give `child` its files 0-2 from `parent` (see spawn_request). */
bool syscall_inherit_files(struct thread *parent, struct thread *child, const int fds[3]);

/* Open standard input, output and errors (file descriptors 0, 1 and 2)
   for a new program. False if out of memory. */
bool syscall_open_standard(struct thread *t);

/* Close every file a program that ended left open, sockets included
   (step 51). Never waits: the idle thread calls it. */
void syscall_close_all(struct thread *t);

/* Let programs use the syscall instruction on this CPU (beside int 0x80,
   which still works). Each CPU calls it once. */
void syscall_init_cpu(void);

/* Called by interrupt_dispatch for vector 0x80, and by syscall_entry.asm
   for the syscall instruction, with the same kind of frame. */
void syscall_dispatch(struct interrupt_frame *frame);

/* Copy to and from a program's memory, checking the address first (step 39).
   False if it is not the program's, or not writable for copy_to_user. */
bool copy_from_user(void *to, uint64_t from, uint64_t length);
bool copy_to_user(uint64_t to, const void *from, uint64_t length);

/* End the running program with exit code `code`. */
__attribute__((noreturn)) void exit_program(int64_t code);

/* For mmap (mmap.c): the disk file open as `fd` in the running program. */
struct vfs_node;
bool syscall_file_node(int fd, struct vfs_node *node);
