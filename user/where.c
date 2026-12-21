/* where: print where this program's code, data and stack are (step 41).
   Run it a few times: with ASLR on, the stack moves every time. */
#include "syscall.h"

static int a_global = 1;

int main(void) {
    int a_local = 2;
    print("code  (main):     ");
    print_hex((uint64_t)main);
    print("\ndata  (a global): ");
    print_hex((uint64_t)&a_global);
    print("\nstack (a local):  ");
    print_hex((uint64_t)&a_local);
    print("\n");
    return a_global + a_local - 3;          /* 0: uses both, so neither goes away */
}
