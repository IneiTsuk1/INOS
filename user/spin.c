#include "syscall.h"

/* Use the CPU and never stop: something to kill with Ctrl+C or kill,
   and to watch with cpus. Each copy keeps one CPU busy. */
int main(void) {
    print("Spinning: press Ctrl+C (or use kill) to stop me.\n");
    volatile uint64_t count = 0;
    for (;;) count++;
}
