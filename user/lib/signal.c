/* Signals. The kernel enters a handler as if the program had called it,
   with a return address that points here: the trampoline, which asks the
   kernel to put the interrupted registers back (sigreturn). */
#include "libc.h"

void signal_trampoline(void);
__asm__(".text\n"
        ".global signal_trampoline\n"
        "signal_trampoline:\n"
        "    mov $42, %eax\n"            /* SYS_SIGRETURN; never returns */
        "    syscall\n"
        "    ud2\n");

signal_handler signal(int sig, signal_handler handler) {
    return (signal_handler)syscall3(SYS_SIGNAL, (uint64_t)sig, (uint64_t)handler,
                                    (uint64_t)signal_trampoline);
}
