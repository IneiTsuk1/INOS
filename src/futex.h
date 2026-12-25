#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Futexes (fast user-space mutexes), for threads in programs. A program
   keeps a lock or a condition in a 32-bit word of its own memory and
   changes it with atomic instructions; only when a thread must wait does
   it ask the kernel: futex_wait sleeps if the word still holds what it
   saw, and futex_wake wakes those sleeping on the word. A wake that comes
   between the program's look and its futex_wait is not lost: the wait
   reads the word again under the same lock that futex_wake takes.

   A word in a process's own memory is told apart by address space and
   address. One in memory mapped MAP_SHARED is told apart by where it is in
   RAM, so that programs which map it at different addresses meet there.
   `own` says the caller knows that it is its own (FUTEX_PRIVATE_FLAG): then
   the memory map need not be looked at. */

/* Sleep while the word at `address` is `expected`, for at most `ns`
   nanoseconds (0: no limit). 0 when woken (or early: callers look
   again), -EAGAIN if the word was not `expected`, -ETIMEDOUT, -EINTR
   (a signal), -EFAULT or -EINVAL (not 4-byte aligned). */
int64_t futex_wait(uint64_t address, uint32_t expected, uint64_t ns, bool own);

/* Wake up to `count` threads sleeping on the word at `address`. Returns
   how many were woken. */
int64_t futex_wake(uint64_t address, uint64_t count, bool own);
