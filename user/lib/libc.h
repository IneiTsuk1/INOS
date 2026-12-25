/* A small C library for user programs: strings, stdio, printf, malloc,
   maths, and POSIX wrappers for every system call. Every program is linked with it
   (the .c files in user/lib), but only the functions it uses end up in
   its file. This header brings in all of it; the POSIX headers (unistd.h,
   fcntl.h, sys/wait.h ...) can also be included one by one. Programs never
   need a system call number: sys/syscall.h is the library's own. */
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "errno.h"
#include "assert.h"
#include "ctype.h"
#include "locale.h"
#include "math.h"
#include "setjmp.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "unistd.h"
#include "fcntl.h"
#include "dirent.h"
#include "fnmatch.h"
#include "poll.h"
#include "pthread.h"
#include "sched.h"
#include "semaphore.h"
#include "signal.h"
#include "time.h"
#include "sys/eventfd.h"
#include "sys/mman.h"
#include "sys/random.h"
#include "sys/reboot.h"
#include "sys/resource.h"
#include "sys/stat.h"
#include "sys/sysinfo.h"
#include "sys/time.h"
#include "sys/types.h"
#include "sys/un.h"
#include "sys/utsname.h"
#include "sys/wait.h"
#include "termios.h"
#include "pwd.h"
#include "grp.h"
#include "shadow.h"
#include "crypt.h"
#include "sha256.h"
#include "inos.h"
