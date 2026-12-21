/* Every program starts here. The kernel jumps to _start (the ELF entry
   point), which runs main and then ends the program with its result. */
#include "syscall.h"

int main(void);

void _start(void) {
    exit(main());
}
