#include <stdint.h>
#include "klog.h"

static char ring[KLOG_SIZE];
static volatile uint64_t written;       /* characters ever; the next goes to written % KLOG_SIZE */

void klog_putc(char c) {
    ring[written % KLOG_SIZE] = c;
    written++;
}

void klog_tail(int lines, size_t width, void (*put)(char c)) {
    uint64_t end = written, first = end > KLOG_SIZE ? end - KLOG_SIZE : 0;
    if (lines <= 0) return;
    while (end > first && ring[(end - 1) % KLOG_SIZE] == '\n') end--;       /* empty lines at the end */
    uint64_t start = end;
    while (start > first) {
        if (ring[(start - 1) % KLOG_SIZE] == '\n' && --lines == 0) break;
        start--;
    }
    size_t column = 0;
    for (uint64_t i = start; i < end; i++) {
        char c = ring[i % KLOG_SIZE];
        if (c == '\n') {
            put('\n');
            column = 0;
        } else if (c >= ' ' && column < width) {        /* no colours, no carriage returns */
            put(c);
            column++;
        }
    }
    if (end > start) put('\n');
}
