/* gs: try to read what GS points at, the way the kernel finds its
   struct cpu. In user mode GS holds the program's own value (0), not the
   kernel's, so this reads address 0, which is not mapped: a page fault. */
#include "syscall.h"

int main(void) {
    print("Reading gs:0 ...\n");
    uint64_t value;
    __asm__ volatile ("mov %%gs:0, %0" : "=r"(value));
    print("It worked?! It holds ");
    print_hex(value);
    print("\n");
    return 0;
}
