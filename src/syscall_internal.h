/* Shared by the files that implement system calls: syscall.c, which has the
   table, and a sys_*.c for each subsystem. Not for the rest of the kernel:
   that uses syscall.h. Calls that work on descriptors use open_file.h too. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "idt.h"
#include "usercopy.h"
#include "inos/abi.h"
#include "inos/errno.h"
#include "inos/syscalls.h"

/* Every system call has this shape: it takes the frame (arguments in
   rdi, rsi, rdx, r10, r8, r9, as ARG1 to ARG6) and returns a result, or
   -errno. The dispatcher puts that in the program's rax. */
typedef int64_t (*syscall_fn)(struct interrupt_frame *f);

#define ARG1 (f->rdi)
#define ARG2 (f->rsi)
#define ARG3 (f->rdx)
#define ARG4 (f->r10)
#define ARG5 (f->r8)
#define ARG6 (f->r9)

/* What a call that a signal interrupted returns, instead of -EINTR, if it
   has a time limit: it must not start again (SA_RESTART), or it would wait
   all that time once more. The program sees EINTR. Not in errno.h: no
   program ever gets this number. */
#define EINTR_TIMED 512

#define IO_MAX 65536                /* the most one read or write may move */

/* Paths (sys_fs.c). */

/* Copy a path from a program and make it whole, from its working
   directory, into `path` (PATH_MAX bytes). 0 or -errno. */
int64_t user_path(uint64_t address, char *path);

/* Why a path could not be found: -ENOENT, or -ENOTDIR if a directory on
   the way is a file. */
int64_t path_error(const char *path);

/* `path` without its last name, in `parent` (PATH_MAX bytes). */
void parent_of(const char *path, char *parent);

/* May the caller add an entry to, or (with `entry`) take `entry` out of, the
   directory that holds `path`? 0, or why not. */
struct vfs_node;
int64_t may_change_entry(const char *path, const struct vfs_node *entry);

/* Read a program's struct net_address (sys_net.c). */
struct net_addr;
int64_t net_address_from_user(uint64_t address, struct net_addr *out, uint16_t *port);

/* Processes (sys_proc.c). */
int64_t sys_exit(struct interrupt_frame *f);
int64_t sys_fork(struct interrupt_frame *f);
int64_t sys_execve(struct interrupt_frame *f);
int64_t sys_waitpid(struct interrupt_frame *f);
int64_t sys_ptrace(struct interrupt_frame *f);                  /* sys_trace.c */
int64_t sys_getpid(struct interrupt_frame *f);
int64_t sys_getppid(struct interrupt_frame *f);
int64_t sys_sched_yield(struct interrupt_frame *f);
int64_t sys_sched_setaffinity(struct interrupt_frame *f);
int64_t sys_sched_getaffinity(struct interrupt_frame *f);
int64_t sys_getcpu(struct interrupt_frame *f);
int64_t sys_getpriority(struct interrupt_frame *f);
int64_t sys_setpriority(struct interrupt_frame *f);
int64_t sys_getrlimit(struct interrupt_frame *f);
int64_t sys_setrlimit(struct interrupt_frame *f);
int64_t sys_setsid(struct interrupt_frame *f);
int64_t sys_getsid(struct interrupt_frame *f);
int64_t sys_setpgid(struct interrupt_frame *f);
int64_t sys_getpgid(struct interrupt_frame *f);
int64_t sys_spawn(struct interrupt_frame *f);

/* The system log (sys_log.c). */
int64_t sys_log_write(struct interrupt_frame *f);
int64_t sys_log_read(struct interrupt_frame *f);

/* Scheduling classes and CPU limits (sys_sched.c). */
int64_t sys_sched_setattr(struct interrupt_frame *f);
int64_t sys_sched_getattr(struct interrupt_frame *f);
int64_t sys_cpu_limit(struct interrupt_frame *f);

/* Threads in programs (sys_thread.c). */
int64_t sys_thread_spawn(struct interrupt_frame *f);
int64_t sys_thread_exit(struct interrupt_frame *f);
int64_t sys_gettid(struct interrupt_frame *f);
int64_t sys_set_tls(struct interrupt_frame *f);
int64_t sys_futex(struct interrupt_frame *f);

/* Memory (sys_memory.c). */
int64_t sys_mmap(struct interrupt_frame *f);
int64_t sys_munmap(struct interrupt_frame *f);
int64_t sys_mprotect(struct interrupt_frame *f);
int64_t sys_brk(struct interrupt_frame *f);
int64_t sys_mlock(struct interrupt_frame *f);
int64_t sys_munlock(struct interrupt_frame *f);
int64_t sys_msync(struct interrupt_frame *f);
int64_t sys_madvise(struct interrupt_frame *f);
int64_t sys_vmstat(struct interrupt_frame *f);

/* Signals (sys_signal.c). */
int64_t sys_kill(struct interrupt_frame *f);
int64_t sys_sigaction(struct interrupt_frame *f);
int64_t sys_sigprocmask(struct interrupt_frame *f);
int64_t sys_sigpending(struct interrupt_frame *f);
int64_t sys_sigsuspend(struct interrupt_frame *f);
int64_t sys_sigaltstack(struct interrupt_frame *f);
int64_t sys_pause(struct interrupt_frame *f);
int64_t sys_alarm(struct interrupt_frame *f);

/* Open files (sys_file.c). */
int64_t sys_read(struct interrupt_frame *f);
int64_t sys_write(struct interrupt_frame *f);
int64_t sys_close(struct interrupt_frame *f);
int64_t sys_lseek(struct interrupt_frame *f);
int64_t sys_ftruncate(struct interrupt_frame *f);
int64_t sys_dup(struct interrupt_frame *f);
int64_t sys_dup2(struct interrupt_frame *f);
int64_t sys_fcntl(struct interrupt_frame *f);
int64_t sys_poll(struct interrupt_frame *f);

/* Paths and file systems (sys_fs.c). */
int64_t sys_open(struct interrupt_frame *f);
int64_t sys_stat(struct interrupt_frame *f);
int64_t sys_lstat(struct interrupt_frame *f);
int64_t sys_fstat(struct interrupt_frame *f);
int64_t sys_access(struct interrupt_frame *f);
int64_t sys_getdents(struct interrupt_frame *f);
int64_t sys_mkdir(struct interrupt_frame *f);
int64_t sys_rmdir(struct interrupt_frame *f);
int64_t sys_unlink(struct interrupt_frame *f);
int64_t sys_rename(struct interrupt_frame *f);
int64_t sys_link(struct interrupt_frame *f);
int64_t sys_symlink(struct interrupt_frame *f);
int64_t sys_readlink(struct interrupt_frame *f);
int64_t sys_chdir(struct interrupt_frame *f);
int64_t sys_chmod(struct interrupt_frame *f);
int64_t sys_chown(struct interrupt_frame *f);
int64_t sys_fchmod(struct interrupt_frame *f);
int64_t sys_fchown(struct interrupt_frame *f);
int64_t sys_getcwd(struct interrupt_frame *f);
int64_t sys_umask(struct interrupt_frame *f);
int64_t sys_sync(struct interrupt_frame *f);
int64_t sys_statvfs(struct interrupt_frame *f);
int64_t sys_mount(struct interrupt_frame *f);
int64_t sys_mount_flags(struct interrupt_frame *f);
int64_t sys_disk_read(struct interrupt_frame *f);
int64_t sys_disk_write(struct interrupt_frame *f);
int64_t sys_disk_crypt(struct interrupt_frame *f);
int64_t sys_umount(struct interrupt_frame *f);

/* Pipes, shared memory, channels, eventfd and Unix sockets (sys_ipc.c). */
int64_t sys_pipe(struct interrupt_frame *f);
int64_t sys_pipe2(struct interrupt_frame *f);
int64_t sys_shm_open(struct interrupt_frame *f);
int64_t sys_shm_unlink(struct interrupt_frame *f);
int64_t sys_channel_listen(struct interrupt_frame *f);
int64_t sys_channel_connect(struct interrupt_frame *f);
int64_t sys_channel_accept(struct interrupt_frame *f);
int64_t sys_channel_app(struct interrupt_frame *f);
int64_t sys_channel_send(struct interrupt_frame *f);
int64_t sys_channel_receive(struct interrupt_frame *f);
int64_t sys_channel_peer(struct interrupt_frame *f);
int64_t sys_eventfd(struct interrupt_frame *f);
int64_t sys_socketpair(struct interrupt_frame *f);
int64_t sys_unix_socket(struct interrupt_frame *f);
int64_t sys_unix_bind(struct interrupt_frame *f);
int64_t sys_unix_listen(struct interrupt_frame *f);
int64_t sys_unix_accept(struct interrupt_frame *f);
int64_t sys_unix_connect(struct interrupt_frame *f);
int64_t sys_unix_send(struct interrupt_frame *f);
int64_t sys_unix_receive(struct interrupt_frame *f);
int64_t sys_unix_shutdown(struct interrupt_frame *f);
int64_t sys_unix_peer(struct interrupt_frame *f);

/* The network (sys_net.c). */
int64_t sys_socket(struct interrupt_frame *f);
int64_t sys_bind(struct interrupt_frame *f);
int64_t sys_listen(struct interrupt_frame *f);
int64_t sys_accept(struct interrupt_frame *f);
int64_t sys_connect(struct interrupt_frame *f);
int64_t sys_sendto(struct interrupt_frame *f);
int64_t sys_recvfrom(struct interrupt_frame *f);
int64_t sys_socktimeout(struct interrupt_frame *f);
int64_t sys_setsockopt(struct interrupt_frame *f);
int64_t sys_getsockopt(struct interrupt_frame *f);
int64_t sys_shutdown(struct interrupt_frame *f);
int64_t sys_getsockname(struct interrupt_frame *f);
int64_t sys_getpeername(struct interrupt_frame *f);
int64_t sys_ping(struct interrupt_frame *f);
int64_t sys_ping_address(struct interrupt_frame *f);
int64_t sys_net_renew(struct interrupt_frame *f);
int64_t sys_net_configure(struct interrupt_frame *f);

/* Sound (sys_audio.c). */
int64_t sys_audio_open(struct interrupt_frame *f);
int64_t sys_audio_control(struct interrupt_frame *f);

/* The display, which devices there are, and terminals (sys_device.c). */
int64_t sys_device_watch(struct interrupt_frame *f);
int64_t sys_display_open(struct interrupt_frame *f);
int64_t sys_display_info(struct interrupt_frame *f);
int64_t sys_display_present(struct interrupt_frame *f);
int64_t sys_display_cursor(struct interrupt_frame *f);
int64_t sys_display_show(struct interrupt_frame *f);
int64_t sys_display_draw(struct interrupt_frame *f);
int64_t sys_openpty(struct interrupt_frame *f);
int64_t sys_ioctl(struct interrupt_frame *f);

/* Users, capabilities and kernel modules (sys_security.c). */
int64_t sys_getuid(struct interrupt_frame *f);
int64_t sys_geteuid(struct interrupt_frame *f);
int64_t sys_getgid(struct interrupt_frame *f);
int64_t sys_getegid(struct interrupt_frame *f);
int64_t sys_setuid(struct interrupt_frame *f);
int64_t sys_seteuid(struct interrupt_frame *f);
int64_t sys_setgid(struct interrupt_frame *f);
int64_t sys_setegid(struct interrupt_frame *f);
int64_t sys_capabilities(struct interrupt_frame *f);
int64_t sys_deny(struct interrupt_frame *f);
int64_t sys_module_load(struct interrupt_frame *f);
int64_t sys_module_unload(struct interrupt_frame *f);

/* Time and the system (sys_time.c). */
int64_t sys_clock_gettime(struct interrupt_frame *f);
int64_t sys_clock_getres(struct interrupt_frame *f);
int64_t sys_gettimeofday(struct interrupt_frame *f);
int64_t sys_nanosleep(struct interrupt_frame *f);
int64_t sys_clock_nanosleep(struct interrupt_frame *f);
int64_t sys_uname(struct interrupt_frame *f);
int64_t sys_sysinfo(struct interrupt_frame *f);
int64_t sys_getrandom(struct interrupt_frame *f);
int64_t sys_reboot(struct interrupt_frame *f);
