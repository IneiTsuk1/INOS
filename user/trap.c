/* trap: raise a debug exception from user mode by setting the trap flag
   (step 45). Its stub must swapgs, like any entry from user mode; the
   paranoid entry finds that out by reading the GS base. */
#include "syscall.h"

int main(void) {
    print("trap: single-stepping one instruction...\n");
    /* Bit 8 of RFLAGS, the trap flag: after the next instruction the CPU
       raises a debug exception. Programs may set it themselves. */
    __asm__ volatile ("pushfq; orq $0x100, (%%rsp); popfq; nop" : : : "memory");
    print("trap: back in the program\n");
    return 0;
}
