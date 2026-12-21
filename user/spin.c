#include "syscall.h"

/* Use the CPU and never stop: something to kill with Ctrl+C or kill,
   and to watch with cpus or top. Each copy keeps one CPU busy.
   "spin 10" runs at nice 10 (low priority), "spin -5" at -5. */
int main(void) {
    char text[16];
    int64_t length = args(text, sizeof(text));
    if (length > 0) {
        int value = 0, i = 0;
        bool negative = text[0] == '-';
        if (negative) i++;
        for (; i < length && text[i] >= '0' && text[i] <= '9'; i++) value = value * 10 + text[i] - '0';
        if (nice(negative ? -value : value) < 0) print_error("spin: nice must be -10 to 10\n");
    }
    print("Spinning: press Ctrl+C (or use kill) to stop me.\n");
    volatile uint64_t count = 0;
    for (;;) count++;
}
