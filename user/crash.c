#include "syscall.h"

int main(void) {
    print("I am going to write to the kernel's memory...\n");
    volatile int *kernel = (volatile int *)0xffffffff80000000;
    *kernel = 42;                   /* the CPU stops this: a page fault */
    print("If you can read this, the protection failed!\n");
    return 1;
}
