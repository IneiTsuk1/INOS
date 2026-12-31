#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

/* A small printf for the kernel. Supports %s %c %d %u %x %p %%,
   the "l" size prefix (%ld, %lu, %lx), and a width such as %016lx. */
void kprintf(const char *format, ...);

/* The same, with the arguments already gathered by va_start. */
void kvprintf(const char *format, va_list args);

/* Only the formatting: every character goes to `put`. No locks and no memory,
   so a panic can use it (panic.c). */
void print_format(void (*put)(char c), const char *format, va_list args);

/* Text caught by print_capture_start, in memory from kmalloc. */
struct captured {
    char *data;                     /* '\0'-terminated; NULL if nothing yet */
    size_t length, capacity;
};

/* Catching what one thread prints. Set `output` and `errors` (either can
   be NULL: that kind then goes on to where it went before) and start it.
   Several threads can each have one (the commands of a pipeline), and one
   thread several: the newest comes first. Other threads still print to
   the screen. */
struct print_capture {
    struct captured *output, *errors;
    /* Optional: called by the capturing thread after it printed the end of
       a line, or a lot, to `output`, whenever it may sleep: not in an
       interrupt, nor holding a lock or a mutex. It can then pass the text
       on (print_capture_take). What is printed while the thread may not
       sleep waits in `output` until the next call, or the end. */
    void (*ready)(struct print_capture *c);
    /* Set by print_capture_start. */
    struct thread *thread;          /* only compared, never followed */
    struct print_capture *next;
};

void print_capture_start(struct print_capture *c);
void print_capture_stop(struct print_capture *c);

/* Take what `output` holds, leaving it empty. The caller kfrees the data. */
struct captured print_capture_take(struct print_capture *c);

/* Is the calling thread's output being caught? */
bool print_capturing(void);

/* Everything the calling thread prints (output and errors) goes into
   `into` until print_into_stop, whatever else is capturing: for making
   text in memory with the usual printing functions (/proc). Nests:
   pass print_into_stop what print_into_start returned. */
struct captured *print_into_start(struct captured *into);
void print_into_stop(struct captured *before);

/* Print an error. Errors go to the screen even while output is captured,
   so they are seen rather than lost in a file. Only "2> file" catches them. */
void kprintf_error(const char *format, ...);
void kvprintf_error(const char *format, va_list args);

/* Print on the screen whatever is captured: for questions to the user. */
void kvprintf_screen(const char *format, va_list args);

/* Print `length` bytes as they are, as output or as errors: what a
   program writes to file descriptor 1 or 2. */
void print_bytes(const char *data, size_t length, bool error);

/* Show on the console what a program put in the system log itself. */
void print_logged(const char *program, const char *text, size_t length);

/* Is someone printing now? (The lockup watchdog prints from a timer
   interrupt, and must not wait for a CPU that is stuck while printing.) */
bool print_busy(void);
