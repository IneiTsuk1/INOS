#include "libc.h"

int main(void) {
    print("Hello from a C program in user mode!\n");
    print("My thread id is ");
    print_number(getpid());
    print("\n");

    for (int i = 1; i <= 3; i++) {
        print("Counting: ");
        print_number(i);
        print("\n");
        usleep(500 * 1000);
    }
    print("The system has been up for ");
    print_number(uptime());
    print(" ms. Goodbye!\n");
    return 0;
}
