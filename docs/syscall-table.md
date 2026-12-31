# System calls by number

Made by `tools/syscall_docs.py` from `include/inos/syscalls.h`, the table in
`src/syscall.c` and [syscalls.md](syscalls.md), which says what each one does.
Do not edit it: run `make syscall-docs` after a change. `make check-docs`, and so
GitHub Actions, fails when it is out of date.

| # | Name in the header | Call | Arguments | Kernel function | In | Status |
| ---: | --- | --- | ---: | --- | --- | --- |
| 0 | `SYS_READ` | `read` | 3 | `sys_read` | [src/sys_file.c](../src/sys_file.c) | yes |
| 1 | `SYS_WRITE` | `write` | 3 | `sys_write` | [src/sys_file.c](../src/sys_file.c) | yes |
| 2 | `SYS_OPEN` | `open` | 3 | `sys_open` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 3 | `SYS_CLOSE` | `close` | 1 | `sys_close` | [src/sys_file.c](../src/sys_file.c) | yes |
| 4 | `SYS_LSEEK` | `lseek` | 3 | `sys_lseek` | [src/sys_file.c](../src/sys_file.c) | yes |
| 5 | `SYS_STAT` | `stat` | 2 | `sys_stat` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 6 | `SYS_FSTAT` | `fstat` | 1 | `sys_fstat` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 7 | `SYS_LSTAT` | `lstat` | 2 | `sys_lstat` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 8 | `SYS_ACCESS` | `access` | 2 | `sys_access` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 9 | `SYS_DUP` | `dup` | 1 | `sys_dup` | [src/sys_file.c](../src/sys_file.c) | yes |
| 10 | `SYS_DUP2` | `dup2` | 2 | `sys_dup2` | [src/sys_file.c](../src/sys_file.c) | yes |
| 11 | `SYS_PIPE` | `pipe` | 1 | `sys_pipe` | [src/sys_ipc.c](../src/sys_ipc.c) | yes |
| 12 | `SYS_PIPE2` | `pipe2` | 2 | `sys_pipe2` | [src/sys_ipc.c](../src/sys_ipc.c) | yes |
| 13 | `SYS_GETDENTS` | `getdents` | 3 | `sys_getdents` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 14 | `SYS_MKDIR` | `mkdir` | 2 | `sys_mkdir` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 15 | `SYS_RMDIR` | `rmdir` | 1 | `sys_rmdir` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 16 | `SYS_UNLINK` | `unlink` | 1 | `sys_unlink` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 17 | `SYS_RENAME` | `rename` | 2 | `sys_rename` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 18 | `SYS_LINK` | `link` | 2 | `sys_link` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 19 | `SYS_SYMLINK` | `symlink` | 2 | `sys_symlink` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 20 | `SYS_READLINK` | `readlink` | 3 | `sys_readlink` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 21 | `SYS_CHDIR` | `chdir` | 1 | `sys_chdir` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 22 | `SYS_GETCWD` | `getcwd` | 2 | `sys_getcwd` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 23 | `SYS_UMASK` | `umask` | 1 | `sys_umask` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 24 | `SYS_CHMOD` | `chmod` | 2 | `sys_chmod` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 25 | `SYS_FCHMOD` | `fchmod` | 2 | `sys_fchmod` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 26 | `SYS_CHOWN` | `chown` | 3 | `sys_chown` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 27 | `SYS_FCHOWN` | `fchown` | 3 | `sys_fchown` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 28 | `SYS_SYNC` | `sync` | 0 | `sys_sync` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 29 | `SYS_FCNTL` | `fcntl` | 3 | `sys_fcntl` | [src/sys_file.c](../src/sys_file.c) | yes |
| 30 | `SYS_FTRUNCATE` | `ftruncate` | 2 | `sys_ftruncate` | [src/sys_file.c](../src/sys_file.c) | partial |
| 31 | `SYS_POLL` | `poll` | 3 | `sys_poll` | [src/sys_file.c](../src/sys_file.c) | yes |
| 32 | `SYS_IOCTL` | `ioctl` | 3 | `sys_ioctl` | [src/sys_device.c](../src/sys_device.c) | partial |
| 33 | `SYS_STATVFS` | `statvfs` | 2 | `sys_statvfs` | [src/sys_fs.c](../src/sys_fs.c) | yes |
| 34 | `SYS_MOUNT` | `mount` | 0 | `sys_mount` | [src/sys_fs.c](../src/sys_fs.c) | inos's own |
| 35 | `SYS_UMOUNT` | `umount` | 1 | `sys_umount` | [src/sys_fs.c](../src/sys_fs.c) | inos's own |
| 36 | `SYS_MOUNT_FLAGS` | `mount_flags` | 4 | `sys_mount_flags` | [src/sys_fs.c](../src/sys_fs.c) | inos's own |
| 37 | `SYS_DISK_READ` | `disk_read` | 0 | `sys_disk_read` | [src/sys_fs.c](../src/sys_fs.c) | inos's own |
| 38 | `SYS_DISK_WRITE` | `disk_write` | 0 | `sys_disk_write` | [src/sys_fs.c](../src/sys_fs.c) | inos's own |
| 39 | `SYS_DISK_CRYPT` | `disk_crypt` | 1 | `sys_disk_crypt` | [src/sys_fs.c](../src/sys_fs.c) | inos's own |
| 40 | `SYS_EXIT` | `exit` | 1 | `sys_exit` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 41 | `SYS_FORK` | `fork` | 0 | `sys_fork` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 42 | `SYS_EXECVE` | `execve` | 3 | `sys_execve` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 43 | `SYS_WAITPID` | `waitpid` | 3 | `sys_waitpid` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 44 | `SYS_GETPID` | `getpid` | 0 | `sys_getpid` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 45 | `SYS_GETPPID` | `getppid` | 0 | `sys_getppid` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 46 | `SYS_KILL` | `kill` | 2 | `sys_kill` | [src/sys_signal.c](../src/sys_signal.c) | yes |
| 47 | `SYS_SCHED_YIELD` | `sched_yield` | 0 | `sys_sched_yield` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 48 | `SYS_NANOSLEEP` | `nanosleep` | 2 | `sys_nanosleep` | [src/sys_time.c](../src/sys_time.c) | yes |
| 49 | `SYS_GETPRIORITY` | `getpriority` | 2 | `sys_getpriority` | [src/sys_proc.c](../src/sys_proc.c) | partial |
| 50 | `SYS_SETPRIORITY` | `setpriority` | 3 | `sys_setpriority` | [src/sys_proc.c](../src/sys_proc.c) | partial |
| 51 | `SYS_GETRLIMIT` | `getrlimit` | 2 | `sys_getrlimit` | [src/sys_proc.c](../src/sys_proc.c) | partial |
| 52 | `SYS_SETRLIMIT` | `setrlimit` | 2 | `sys_setrlimit` | [src/sys_proc.c](../src/sys_proc.c) | partial |
| 53 | `SYS_SETSID` | `setsid` | 0 | `sys_setsid` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 54 | `SYS_GETSID` | `getsid` | 1 | `sys_getsid` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 55 | `SYS_SETPGID` | `setpgid` | 2 | `sys_setpgid` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 56 | `SYS_GETPGID` | `getpgid` | 1 | `sys_getpgid` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 57 | `SYS_SCHED_SETAFFINITY` | `sched_setaffinity` | 3 | `sys_sched_setaffinity` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 58 | `SYS_SCHED_GETAFFINITY` | `sched_getaffinity` | 3 | `sys_sched_getaffinity` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 59 | `SYS_GETCPU` | `getcpu` | 2 | `sys_getcpu` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 60 | `SYS_THREAD_SPAWN` | `thread_spawn` | 5 | `sys_thread_spawn` | [src/sys_thread.c](../src/sys_thread.c) | yes |
| 61 | `SYS_THREAD_EXIT` | `thread_exit` | 0 | `sys_thread_exit` | [src/sys_thread.c](../src/sys_thread.c) | yes |
| 62 | `SYS_GETTID` | `gettid` | 0 | `sys_gettid` | [src/sys_thread.c](../src/sys_thread.c) | yes |
| 63 | `SYS_SET_TLS` | `set_tls` | 1 | `sys_set_tls` | [src/sys_thread.c](../src/sys_thread.c) | yes |
| 64 | `SYS_FUTEX` | `futex` | 4 | `sys_futex` | [src/sys_thread.c](../src/sys_thread.c) | partial |
| 65 | `SYS_SCHED_SETATTR` | `sched_setattr` | 2 | `sys_sched_setattr` | [src/sys_sched.c](../src/sys_sched.c) | yes |
| 66 | `SYS_SCHED_GETATTR` | `sched_getattr` | 2 | `sys_sched_getattr` | [src/sys_sched.c](../src/sys_sched.c) | yes |
| 67 | `SYS_CPU_LIMIT` | `cpu_limit` | 2 | `sys_cpu_limit` | [src/sys_sched.c](../src/sys_sched.c) | yes |
| 70 | `SYS_MMAP` | `mmap` | 6 | `sys_mmap` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 71 | `SYS_MUNMAP` | `munmap` | 2 | `sys_munmap` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 72 | `SYS_MPROTECT` | `mprotect` | 3 | `sys_mprotect` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 73 | `SYS_BRK` | `brk` | 1 | `sys_brk` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 74 | `SYS_MLOCK` | `mlock` | 2 | `sys_mlock` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 75 | `SYS_MUNLOCK` | `munlock` | 2 | `sys_munlock` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 76 | `SYS_MSYNC` | `msync` | 3 | `sys_msync` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 77 | `SYS_MADVISE` | `madvise` | 3 | `sys_madvise` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 90 | `SYS_SIGACTION` | `sigaction` | 3 | `sys_sigaction` | [src/sys_signal.c](../src/sys_signal.c) | yes |
| 91 | `SYS_SIGPROCMASK` | `sigprocmask` | 3 | `sys_sigprocmask` | [src/sys_signal.c](../src/sys_signal.c) | yes |
| 92 | `SYS_SIGPENDING` | `sigpending` | 1 | `sys_sigpending` | [src/sys_signal.c](../src/sys_signal.c) | yes |
| 93 | `SYS_SIGSUSPEND` | `sigsuspend` | 1 | `sys_sigsuspend` | [src/sys_signal.c](../src/sys_signal.c) | yes |
| 94 | `SYS_SIGALTSTACK` | `sigaltstack` | 2 | `sys_sigaltstack` | [src/sys_signal.c](../src/sys_signal.c) | yes |
| 95 | `SYS_PAUSE` | `pause` | 0 | `sys_pause` | [src/sys_signal.c](../src/sys_signal.c) | yes |
| 96 | `SYS_SIGRETURN` | `sigreturn` | 0 | `syscall_dispatch` | [src/syscall.c](../src/syscall.c) | yes |
| 97 | `SYS_ALARM` | `alarm` | 1 | `sys_alarm` | [src/sys_signal.c](../src/sys_signal.c) | yes |
| 110 | `SYS_GETUID` | `getuid` | 0 | `sys_getuid` | [src/sys_security.c](../src/sys_security.c) | yes |
| 111 | `SYS_GETEUID` | `geteuid` | 0 | `sys_geteuid` | [src/sys_security.c](../src/sys_security.c) | yes |
| 112 | `SYS_GETGID` | `getgid` | 0 | `sys_getgid` | [src/sys_security.c](../src/sys_security.c) | yes |
| 113 | `SYS_GETEGID` | `getegid` | 0 | `sys_getegid` | [src/sys_security.c](../src/sys_security.c) | yes |
| 114 | `SYS_SETUID` | `setuid` | 1 | `sys_setuid` | [src/sys_security.c](../src/sys_security.c) | yes |
| 115 | `SYS_SETEUID` | `seteuid` | 1 | `sys_seteuid` | [src/sys_security.c](../src/sys_security.c) | yes |
| 116 | `SYS_SETGID` | `setgid` | 1 | `sys_setgid` | [src/sys_security.c](../src/sys_security.c) | yes |
| 117 | `SYS_SETEGID` | `setegid` | 1 | `sys_setegid` | [src/sys_security.c](../src/sys_security.c) | yes |
| 118 | `SYS_CAPABILITIES` | `capabilities` | 2 | `sys_capabilities` | [src/sys_security.c](../src/sys_security.c) | inos's own |
| 130 | `SYS_UNAME` | `uname` | 1 | `sys_uname` | [src/sys_time.c](../src/sys_time.c) | yes |
| 131 | `SYS_GETTIMEOFDAY` | `gettimeofday` | 2 | `sys_gettimeofday` | [src/sys_time.c](../src/sys_time.c) | yes |
| 132 | `SYS_CLOCK_GETTIME` | `clock_gettime` | 2 | `sys_clock_gettime` | [src/sys_time.c](../src/sys_time.c) | yes |
| 133 | `SYS_CLOCK_GETRES` | `clock_getres` | 2 | `sys_clock_getres` | [src/sys_time.c](../src/sys_time.c) | yes |
| 134 | `SYS_CLOCK_NANOSLEEP` | `clock_nanosleep` | 4 | `sys_clock_nanosleep` | [src/sys_time.c](../src/sys_time.c) | partial |
| 135 | `SYS_SYSINFO` | `sysinfo` | 1 | `sys_sysinfo` | [src/sys_time.c](../src/sys_time.c) | yes |
| 136 | `SYS_GETRANDOM` | `getrandom` | 3 | `sys_getrandom` | [src/sys_time.c](../src/sys_time.c) | yes |
| 137 | `SYS_REBOOT` | `reboot` | 1 | `sys_reboot` | [src/sys_time.c](../src/sys_time.c) | yes |
| 138 | `SYS_LOG_WRITE` | `log_write` | 1 | `sys_log_write` | [src/sys_log.c](../src/sys_log.c) | inos's own |
| 139 | `SYS_LOG_READ` | `log_read` | 1 | `sys_log_read` | [src/sys_log.c](../src/sys_log.c) | inos's own |
| 150 | `SYS_SOCKET` | `socket` | 1 | `sys_socket` | [src/sys_net.c](../src/sys_net.c) | partial |
| 151 | `SYS_BIND` | `bind` | 2 | `sys_bind` | [src/sys_net.c](../src/sys_net.c) | partial |
| 152 | `SYS_LISTEN` | `listen` | 1 | `sys_listen` | [src/sys_net.c](../src/sys_net.c) | partial |
| 153 | `SYS_ACCEPT` | `accept` | 2 | `sys_accept` | [src/sys_net.c](../src/sys_net.c) | partial |
| 154 | `SYS_CONNECT` | `connect` | 2 | `sys_connect` | [src/sys_net.c](../src/sys_net.c) | partial |
| 155 | `SYS_SENDTO` | `sendto` | 4 | `sys_sendto` | [src/sys_net.c](../src/sys_net.c) | partial |
| 156 | `SYS_RECVFROM` | `recvfrom` | 4 | `sys_recvfrom` | [src/sys_net.c](../src/sys_net.c) | partial |
| 157 | `SYS_SOCKTIMEOUT` | `socktimeout` | 2 | `sys_socktimeout` | [src/sys_net.c](../src/sys_net.c) | partial |
| 158 | `SYS_PING` | `ping` | 3 | `sys_ping` | [src/sys_net.c](../src/sys_net.c) | inos's own |
| 159 | `SYS_NET_RENEW` | `net_renew` | 0 | `sys_net_renew` | [src/sys_net.c](../src/sys_net.c) | inos's own |
| 160 | `SYS_SETSOCKOPT` | `setsockopt` | 5 | `sys_setsockopt` | [src/sys_net.c](../src/sys_net.c) | partial |
| 161 | `SYS_GETSOCKOPT` | `getsockopt` | 5 | `sys_getsockopt` | [src/sys_net.c](../src/sys_net.c) | partial |
| 162 | `SYS_SHUTDOWN` | `shutdown` | 2 | `sys_shutdown` | [src/sys_net.c](../src/sys_net.c) | partial |
| 163 | `SYS_GETSOCKNAME` | `getsockname` | 2 | `sys_getsockname` | [src/sys_net.c](../src/sys_net.c) | partial |
| 164 | `SYS_GETPEERNAME` | `getpeername` | 2 | `sys_getpeername` | [src/sys_net.c](../src/sys_net.c) | partial |
| 165 | `SYS_PING_ADDRESS` | `ping_address` | 3 | `sys_ping_address` | [src/sys_net.c](../src/sys_net.c) | inos's own |
| 166 | `SYS_NET_CONFIGURE` | `net_configure` | 1 | `sys_net_configure` | [src/sys_net.c](../src/sys_net.c) | inos's own |
| 180 | `SYS_SHM_OPEN` | `shm_open` | 3 | `sys_shm_open` | [src/sys_ipc.c](../src/sys_ipc.c) | yes |
| 181 | `SYS_SHM_UNLINK` | `shm_unlink` | 1 | `sys_shm_unlink` | [src/sys_ipc.c](../src/sys_ipc.c) | yes |
| 182 | `SYS_CHANNEL_LISTEN` | `channel_listen` | 1 | `sys_channel_listen` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 183 | `SYS_CHANNEL_CONNECT` | `channel_connect` | 1 | `sys_channel_connect` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 184 | `SYS_CHANNEL_ACCEPT` | `channel_accept` | 1 | `sys_channel_accept` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 185 | `SYS_CHANNEL_SEND` | `channel_send` | 4 | `sys_channel_send` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 186 | `SYS_CHANNEL_RECEIVE` | `channel_receive` | 4 | `sys_channel_receive` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 187 | `SYS_CHANNEL_PEER` | `channel_peer` | 2 | `sys_channel_peer` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 188 | `SYS_OPENPTY` | `openpty` | 0 | `sys_openpty` | [src/sys_device.c](../src/sys_device.c) | inos's own |
| 189 | `SYS_EVENTFD` | `eventfd` | 2 | `sys_eventfd` | [src/sys_ipc.c](../src/sys_ipc.c) | yes |
| 190 | `SYS_SOCKETPAIR` | `socketpair` | 1 | `sys_socketpair` | [src/sys_ipc.c](../src/sys_ipc.c) | yes |
| 191 | `SYS_UNIX_SOCKET` | `unix_socket` | 1 | `sys_unix_socket` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 192 | `SYS_UNIX_BIND` | `unix_bind` | 2 | `sys_unix_bind` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 193 | `SYS_UNIX_LISTEN` | `unix_listen` | 2 | `sys_unix_listen` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 194 | `SYS_UNIX_ACCEPT` | `unix_accept` | 2 | `sys_unix_accept` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 195 | `SYS_UNIX_CONNECT` | `unix_connect` | 2 | `sys_unix_connect` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 196 | `SYS_UNIX_SEND` | `unix_send` | 5 | `sys_unix_send` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 197 | `SYS_UNIX_RECEIVE` | `unix_receive` | 5 | `sys_unix_receive` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 198 | `SYS_UNIX_SHUTDOWN` | `unix_shutdown` | 2 | `sys_unix_shutdown` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 199 | `SYS_UNIX_PEER` | `unix_peer` | 2 | `sys_unix_peer` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 200 | `SYS_SPAWN` | `spawn` | 1 | `sys_spawn` | [src/sys_proc.c](../src/sys_proc.c) | yes |
| 204 | `SYS_VMSTAT` | `vmstat` | 1 | `sys_vmstat` | [src/sys_memory.c](../src/sys_memory.c) | yes |
| 205 | `SYS_SYSCALL_STATS` | `syscall_stats` | 2 | `sys_syscall_stats` | [src/syscall.c](../src/syscall.c) | inos's own |
| 208 | `SYS_DISPLAY_OPEN` | `display_open` | 0 | `sys_display_open` | [src/sys_device.c](../src/sys_device.c) | inos's own |
| 209 | `SYS_DISPLAY_PRESENT` | `display_present` | 5 | `sys_display_present` | [src/sys_device.c](../src/sys_device.c) | inos's own |
| 210 | `SYS_DISPLAY_CURSOR` | `display_cursor` | 4 | `sys_display_cursor` | [src/sys_device.c](../src/sys_device.c) | inos's own |
| 211 | `SYS_DISPLAY_INFO` | `display_info` | 2 | `sys_display_info` | [src/sys_device.c](../src/sys_device.c) | inos's own |
| 212 | `SYS_DENY` | `deny` | 2 | `sys_deny` | [src/sys_security.c](../src/sys_security.c) | inos's own |
| 213 | `SYS_MODULE_LOAD` | `module_load` | 1 | `sys_module_load` | [src/sys_security.c](../src/sys_security.c) | inos's own |
| 214 | `SYS_MODULE_UNLOAD` | `module_unload` | 1 | `sys_module_unload` | [src/sys_security.c](../src/sys_security.c) | inos's own |
| 215 | `SYS_DEVICE_WATCH` | `device_watch` | 0 | `sys_device_watch` | [src/sys_device.c](../src/sys_device.c) | inos's own |
| 216 | `SYS_AUDIO_OPEN` | `audio_open` | 1 | `sys_audio_open` | [src/sys_audio.c](../src/sys_audio.c) | inos's own |
| 217 | `SYS_AUDIO_CONTROL` | `audio_control` | 3 | `sys_audio_control` | [src/sys_audio.c](../src/sys_audio.c) | inos's own |
| 218 | `SYS_CHANNEL_APP` | `channel_app` | 3 | `sys_channel_app` | [src/sys_ipc.c](../src/sys_ipc.c) | inos's own |
| 219 | `SYS_PTRACE` | `ptrace` | 2 | `sys_ptrace` | [src/sys_trace.c](../src/sys_trace.c) | inos's own |
| 220 | `SYS_DISPLAY_SHOW` | `display_show` | 3 | `sys_display_show` | [src/sys_device.c](../src/sys_device.c) | inos's own |
| 221 | `SYS_DISPLAY_DRAW` | `display_draw` | 3 | `sys_display_draw` | [src/sys_device.c](../src/sys_device.c) | inos's own |
| 240 | `SYS_BUGGY_PEEK` | `buggy_peek` | 1 | `sys_buggy_peek` | [src/syscall.c](../src/syscall.c) | inos's own |
| 241 | `SYS_BUGGY_CALL` | `buggy_call` | 1 | `sys_buggy_call` | [src/syscall.c](../src/syscall.c) | inos's own |
