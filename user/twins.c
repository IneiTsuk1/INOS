#include "libc.h"

/* A global variable: every copy of this program has it at the same address. */
static uint64_t my_number;

int main(void) {
    my_number = getpid();
    print("Thread ");
    print_number(getpid());
    print(": I put my id in my_number, at address ");
    print_hex((uint64_t)&my_number);
    print("\n");

    usleep(5000 * 1000);                    /* time for you to start another copy */

    print("Thread ");
    print_number(getpid());
    print(": five seconds later, my_number still holds ");
    print_number(my_number);
    print("\n");
    return 0;
}
