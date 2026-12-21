/* gsbase: set this program's GS base with wrgsbase, then keep running
   for a few seconds, so the nmi command can catch it (step 45).
   With FSGSBASE off, wrgsbase is an invalid instruction. */
#include "syscall.h"

int main(void) {
    /* A kernel-looking address: the top bit is set. */
    uint64_t value = 0xffff800000001000;
    __asm__ volatile ("wrgsbase %0" : : "r"(value));
    uint64_t back;
    __asm__ volatile ("rdgsbase %0" : "=r"(back));
    print("gsbase: my GS base is ");
    print_hex(back);
    print("\n");
    uint64_t start = uptime();
    while (uptime() - start < 5000) { }         /* busy for 5 seconds */
    __asm__ volatile ("rdgsbase %0" : "=r"(back));
    print("gsbase: still ");
    print_hex(back);
    print(" after 5 seconds of being interrupted\n");
    return 0;
}
