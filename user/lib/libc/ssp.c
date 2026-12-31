/* Stack canaries in programs (item 73). Programs are built with
   -fstack-protector-strong -mstack-protector-guard=global: a function
   with an array (or a local whose address is taken) keeps a copy of
   __stack_chk_guard just below its return address, and checks it before
   returning. A buffer overflow that reaches the return address has to
   overwrite the copy first, and the check sees that it changed.

   _start (start.c) fills the guard with random bytes before anything
   else runs. Its lowest byte is 0, as glibc does, so a string function
   that runs off the end of a buffer stops at it instead of printing or
   copying the rest of the canary. A forked child keeps its parent's guard
   (every frame on its stack was made with it); execve gets a new one. */
#include <stdint.h>
#include "sys/syscall.h"
#include "signal.h"

uintptr_t __stack_chk_guard;

/* Called when a check fails. The stack is not to be trusted any more, so
   this uses nothing but raw system calls: say so, and end the program
   with SIGABRT (as abort() would, without running atexit functions). */
__attribute__((noreturn, no_stack_protector)) void __stack_chk_fail(void) {
    static const char message[] = "*** stack smashing detected ***: terminated\n";
    __syscall3(SYS_WRITE, 2, (long)message, sizeof(message) - 1);
    long pid = __syscall3(SYS_GETPID, 0, 0, 0);
    __syscall3(SYS_KILL, pid, SIGABRT, 0);
    for (;;) __syscall3(SYS_EXIT, 128 + SIGABRT, 0, 0);
}
