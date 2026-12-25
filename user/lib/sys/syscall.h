/* The raw system call: the C library's own way into the kernel. Programs
   use the functions in unistd.h and the other headers instead; only code
   that measures the call itself (sysbench) needs this.

   The number goes in rax and arguments in rdi, rsi, rdx, r10, r8, r9;
   the syscall instruction overwrites rcx and r11. The kernel returns the
   result, or -errno: __syscall_ret turns that into -1 and errno. */
#pragma once
#include <stdint.h>
#include "inos/syscalls.h"
#include "inos/errno.h"

#ifdef __clang_analyzer__
/* clang --analyze (tests/analyze.sh) does not know that the kernel writes
   through these arguments: to it, they are functions that might. */
long __syscall6(long n, long a1, long a2, long a3, long a4, long a5, long a6);
long __syscall3(long n, long a1, long a2, long a3);
long __syscall4(long n, long a1, long a2, long a3, long a4);
long __syscall5(long n, long a1, long a2, long a3, long a4, long a5);
#else
static inline long __syscall6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long result;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    __asm__ volatile ("syscall"
                      : "=a"(result)
                      : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory");
    return result;
}

static inline long __syscall3(long n, long a1, long a2, long a3) {
    long result;
    __asm__ volatile ("syscall"
                      : "=a"(result)
                      : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return result;
}

static inline long __syscall4(long n, long a1, long a2, long a3, long a4) {
    long result;
    register long r10 __asm__("r10") = a4;
    __asm__ volatile ("syscall"
                      : "=a"(result)
                      : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
                      : "rcx", "r11", "memory");
    return result;
}

static inline long __syscall5(long n, long a1, long a2, long a3, long a4, long a5) {
    long result;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    __asm__ volatile ("syscall"
                      : "=a"(result)
                      : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8)
                      : "rcx", "r11", "memory");
    return result;
}
#endif

#define __syscall0(n)             __syscall3((n), 0, 0, 0)
#define __syscall1(n, a)          __syscall3((n), (long)(a), 0, 0)
#define __syscall2(n, a, b)       __syscall3((n), (long)(a), (long)(b), 0)

/* -errno from the kernel: set errno and give -1, as POSIX functions do. */
long __syscall_ret(long result);

/* The Linux-style generic call: syscall(SYS_GETPID). */
long syscall(long number, ...);
