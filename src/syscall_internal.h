/* Shared by the files that implement system calls (syscall.c, sys_proc.c,
   sys_time.c). Not for the rest of the kernel: that uses syscall.h. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "idt.h"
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

/* Copy a '\0'-terminated string from a program: 0, -EFAULT, or
   -ENAMETOOLONG if it does not fit in `size` bytes. */
int64_t copy_string_from_user(char *out, uint64_t address, size_t size);

/* Copy a path from a program and make it whole, from its working
   directory, into `path` (PATH_MAX bytes). 0 or -errno. */
int64_t user_path(uint64_t address, char *path);

/* Why a path could not be found: -ENOENT, or -ENOTDIR if a directory on
   the way is a file. */
int64_t path_error(const char *path);

/* Processes, memory, signals and users (sys_proc.c). */
int64_t sys_exit(struct interrupt_frame *f);
int64_t sys_fork(struct interrupt_frame *f);
int64_t sys_execve(struct interrupt_frame *f);
int64_t sys_waitpid(struct interrupt_frame *f);
int64_t sys_getpid(struct interrupt_frame *f);
int64_t sys_getppid(struct interrupt_frame *f);
int64_t sys_kill(struct interrupt_frame *f);
int64_t sys_sched_yield(struct interrupt_frame *f);
int64_t sys_getpriority(struct interrupt_frame *f);
int64_t sys_setpriority(struct interrupt_frame *f);
int64_t sys_getrlimit(struct interrupt_frame *f);
int64_t sys_setrlimit(struct interrupt_frame *f);
int64_t sys_setsid(struct interrupt_frame *f);
int64_t sys_getsid(struct interrupt_frame *f);
int64_t sys_setpgid(struct interrupt_frame *f);
int64_t sys_getpgid(struct interrupt_frame *f);
int64_t sys_sched_setaffinity(struct interrupt_frame *f);
int64_t sys_sched_getaffinity(struct interrupt_frame *f);
int64_t sys_sched_setattr(struct interrupt_frame *f);
int64_t sys_sched_getattr(struct interrupt_frame *f);
int64_t sys_cpu_limit(struct interrupt_frame *f);
int64_t sys_getcpu(struct interrupt_frame *f);
int64_t sys_spawn(struct interrupt_frame *f);

/* Threads in programs (sys_thread.c). */
int64_t sys_thread_spawn(struct interrupt_frame *f);
int64_t sys_thread_exit(struct interrupt_frame *f);
int64_t sys_gettid(struct interrupt_frame *f);
int64_t sys_set_tls(struct interrupt_frame *f);
int64_t sys_futex(struct interrupt_frame *f);

int64_t sys_mmap(struct interrupt_frame *f);
int64_t sys_munmap(struct interrupt_frame *f);
int64_t sys_mprotect(struct interrupt_frame *f);
int64_t sys_brk(struct interrupt_frame *f);
int64_t sys_mlock(struct interrupt_frame *f);
int64_t sys_munlock(struct interrupt_frame *f);
int64_t sys_msync(struct interrupt_frame *f);
int64_t sys_madvise(struct interrupt_frame *f);
int64_t sys_vmstat(struct interrupt_frame *f);

int64_t sys_sigaction(struct interrupt_frame *f);
int64_t sys_sigprocmask(struct interrupt_frame *f);
int64_t sys_sigpending(struct interrupt_frame *f);
int64_t sys_sigsuspend(struct interrupt_frame *f);
int64_t sys_sigaltstack(struct interrupt_frame *f);
int64_t sys_pause(struct interrupt_frame *f);
int64_t sys_alarm(struct interrupt_frame *f);

int64_t sys_getuid(struct interrupt_frame *f);
int64_t sys_geteuid(struct interrupt_frame *f);
int64_t sys_deny(struct interrupt_frame *f);
int64_t sys_getgid(struct interrupt_frame *f);
int64_t sys_getegid(struct interrupt_frame *f);
int64_t sys_setuid(struct interrupt_frame *f);
int64_t sys_seteuid(struct interrupt_frame *f);
int64_t sys_setgid(struct interrupt_frame *f);
int64_t sys_setegid(struct interrupt_frame *f);
int64_t sys_capabilities(struct interrupt_frame *f);

/* Disks, the network and the kernel's modules, as a whole (sys_admin.c). */
int64_t sys_statvfs(struct interrupt_frame *f);
int64_t sys_mount(struct interrupt_frame *f);
int64_t sys_umount(struct interrupt_frame *f);
int64_t sys_ping(struct interrupt_frame *f);
int64_t sys_net_renew(struct interrupt_frame *f);
int64_t sys_ping_address(struct interrupt_frame *f);
int64_t sys_net_configure(struct interrupt_frame *f);
int64_t sys_module_load(struct interrupt_frame *f);
int64_t sys_module_unload(struct interrupt_frame *f);

/* Read a program's struct net_address. */
struct net_addr;
int64_t net_address_from_user(uint64_t address, struct net_addr *out, uint16_t *port);

/* Time and the system (sys_time.c). */
int64_t sys_nanosleep(struct interrupt_frame *f);
int64_t sys_uname(struct interrupt_frame *f);
int64_t sys_gettimeofday(struct interrupt_frame *f);
int64_t sys_clock_gettime(struct interrupt_frame *f);
int64_t sys_clock_getres(struct interrupt_frame *f);
int64_t sys_clock_nanosleep(struct interrupt_frame *f);
int64_t sys_sysinfo(struct interrupt_frame *f);
int64_t sys_getrandom(struct interrupt_frame *f);
int64_t sys_reboot(struct interrupt_frame *f);
