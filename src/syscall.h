#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "idt.h"

#include "inos/abi.h"
#include "inos/syscalls.h"

/* System call numbers are in include/inos/syscalls.h, flags and
   structures in include/inos/abi.h: the C library is built from the same
   files. docs/syscalls.md describes the ABI. */

/* The standard file descriptors every program starts with. */
#define STDIN  0
#define STDOUT 1
#define STDERR 2

struct thread;

/* For spawn: give `child` its files 0-2 from `parent` (see spawn_request). */
bool syscall_inherit_files(struct thread *parent, struct thread *child, const int fds[3]);

/* Before `t` first runs: make its descriptor `fd` one end of pipe `p`
   (a new user of that end), in place of what was there. The shell joins
   the programs of "run A | run B" this way. */
struct pipe;
bool syscall_give_pipe(struct thread *t, int fd, struct pipe *p, bool writer);

/* For fork: give `child` all of `parent`'s descriptors. */
bool syscall_fork_files(struct thread *parent, struct thread *child);

/* For execve: close the descriptors marked FD_CLOEXEC. */
void syscall_close_on_exec(struct thread *t);

/* Open standard input, output and errors (file descriptors 0, 1 and 2)
   for a new program. False if out of memory. */
bool syscall_open_standard(struct thread *t);

/* Close every file a program that ended left open, sockets included
   (step 51). Never waits. A program does this itself as it ends
   (thread_exit); the idle thread does it for one that could not. */
void syscall_close_all(struct thread *t);
/* Give back the open files t's system call borrowed (get_file): at the
   end of every call, and when t is freed in the middle of one. */
void syscall_put_borrowed(struct thread *t);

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

/* End it because of signal `sig`: exit code 128 + sig, and its parent's
   waitpid sees WIFSIGNALED. */
__attribute__((noreturn)) void exit_program_signal(int sig);

/* How often each call has run (SYS_COUNT entries), and its name. */
void syscall_get_stats(struct syscall_stat *out);
void syscall_reset_stats(void);

/* Whether system calls run with interrupts on (the default), for the
   syscalls command: off brings back the old way, to compare. */
void syscall_set_irqs(bool on);
bool syscall_irqs(void);
const char *syscall_name(int number);

/* For mmap (mmap.c): the disk file open as `fd` in the running program.
   0, or -EBADF / -EACCES. */
struct vfs_node;
int64_t syscall_file_node(int fd, struct vfs_node *node);

/* The memory object behind descriptor `fd` for a MAP_SHARED mapping: a
   shm object, or a file's (shm.c). A new reference, or -errno: EACCES if
   it is not open for reading (or for writing, with `write`). */
struct mem_object;
int64_t syscall_shared_object(int fd, bool write, struct mem_object **out, bool *read_only);
