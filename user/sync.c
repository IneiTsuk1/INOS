/* sync: put every change on the disks now, and wait until it is there. */
#include "libc.h"

int main(void) {
    sync();
    return 0;
}
