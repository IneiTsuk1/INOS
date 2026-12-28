#pragma once
#include <stddef.h>

/* The last things the kernel printed, for the report of a panic: a ring of
   characters in static memory. It needs no heap, and reading it takes no lock. */
#define KLOG_SIZE 16384             /* a power of two */

/* Add a character. Its one caller, print.c, holds print_lock. */
void klog_putc(char c);

/* Give `put` the last `lines` lines, each with at most `width` characters and
   a '\n' at its end. What is written meanwhile may come out garbled. */
void klog_tail(int lines, size_t width, void (*put)(char c));
