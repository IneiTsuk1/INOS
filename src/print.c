#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include "print.h"
#include "serial.h"
#include "console.h"
#include "lock.h"
#include "heap.h"
#include "string.h"
#include "thread.h"

/* One kprintf at a time, so lines from different threads do not mix. */
static struct lock print_lock;
LOCK_STATS(print, &print_lock, "print");

/* Where a capturing thread's output and errors go, and which thread
   that is. */
static struct captured *capture;
static struct captured *error_capture;
static struct thread *capture_thread;

/* What the kvprintf running now prints: set while holding print_lock. */
enum stream { TO_OUTPUT, TO_ERRORS, TO_SCREEN };
static enum stream printing_to;

/* Add a character to a capture, growing it when it is full. */
static void capture_char(struct captured *into, char c) {
    if (into->length + 2 > into->capacity) {
        size_t capacity = into->capacity ? into->capacity * 2 : 256;
        char *bigger = kmalloc(capacity);
        if (bigger == NULL) return;              /* out of memory: drop it */
        if (into->data) memcpy(bigger, into->data, into->length);
        kfree(into->data);
        into->data = bigger;
        into->capacity = capacity;
    }
    into->data[into->length++] = c;
    into->data[into->length] = '\0';
}

/* Every character the kernel prints goes through here. */
static void put_char(char c) {
    struct thread *t = thread_current();
    /* print_into_start: everything this thread prints goes to memory. */
    if (t && t->print_into) {
        capture_char(t->print_into, c);
        return;
    }
    /* A program the shell is running prints as if it were the shell, so
       "run cat x | wc" catches the program's output too. */
    if (t && t->prints_for) t = t->prints_for;
    if (capture_thread && t == capture_thread && printing_to != TO_SCREEN) {
        struct captured *into = printing_to == TO_ERRORS ? error_capture : capture;
        if (into) {
            capture_char(into, c);
            return;
        }
    }
    serial_putc(c);
    console_putc(c);
}

void print_capture_start(struct captured *output, struct captured *errors) {
    capture = output;
    error_capture = errors;
    capture_thread = thread_current();
}

void print_capture_stop(void) {
    capture_thread = NULL;
    capture = error_capture = NULL;
}

struct captured *print_into_start(struct captured *into) {
    struct thread *t = thread_current();
    struct captured *before = t->print_into;
    t->print_into = into;
    return before;
}

void print_into_stop(struct captured *before) {
    thread_current()->print_into = before;
}

bool print_capturing(void) {
    return capture && capture_thread && thread_current() == capture_thread;
}

static void put_string(const char *s) {
    while (*s) put_char(*s++);
}

/* Print a number in base 10 or 16, padded to `width` with `pad`. */
static void put_number(uint64_t value, int base, bool negative, int width, char pad) {
    char digits[24];
    int count = 0;
    do {
        digits[count++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value != 0);
    if (negative) digits[count++] = '-';
    while (count < width) {
        put_char(pad);
        width--;
    }
    while (count > 0) put_char(digits[--count]);
}

void kprintf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    kvprintf(format, args);
    va_end(args);
}

void kprintf_error(const char *format, ...) {
    va_list args;
    va_start(args, format);
    kvprintf_error(format, args);
    va_end(args);
}

static void kvprint(enum stream stream, const char *format, va_list args);

void kvprintf(const char *format, va_list args) {
    kvprint(TO_OUTPUT, format, args);
}

void kvprintf_error(const char *format, va_list args) {
    kvprint(TO_ERRORS, format, args);
}

void kvprintf_screen(const char *format, va_list args) {
    kvprint(TO_SCREEN, format, args);
}

void print_bytes(const char *data, size_t length, bool error) {
    lock_acquire(&print_lock);
    printing_to = error ? TO_ERRORS : TO_OUTPUT;
    for (size_t i = 0; i < length; i++) put_char(data[i]);
    printing_to = TO_OUTPUT;
    lock_release(&print_lock);
}

static void kvprint(enum stream stream, const char *format, va_list args) {
    lock_acquire(&print_lock);
    printing_to = stream;

    for (const char *p = format; *p != '\0'; p++) {
        if (*p != '%') {
            put_char(*p);
            continue;
        }
        p++;                                   /* skip the '%' */

        char pad = ' ';
        if (*p == '0') { pad = '0'; p++; }
        int width = 0;
        while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        bool is_long = false;
        if (*p == 'l') { is_long = true; p++; }

        switch (*p) {
        case 's': {
            const char *s = va_arg(args, const char *);
            put_string(s ? s : "(null)");
            break;
        }
        case 'c':
            put_char((char)va_arg(args, int));
            break;
        case 'd': {
            int64_t v = is_long ? va_arg(args, int64_t) : va_arg(args, int);
            uint64_t magnitude = v < 0 ? -(uint64_t)v : (uint64_t)v;
            put_number(magnitude, 10, v < 0, width, pad);
            break;
        }
        case 'u':
            put_number(is_long ? va_arg(args, uint64_t) : va_arg(args, unsigned), 10, false, width, pad);
            break;
        case 'x':
            put_number(is_long ? va_arg(args, uint64_t) : va_arg(args, unsigned), 16, false, width, pad);
            break;
        case 'p':
            put_string("0x");
            put_number((uint64_t)va_arg(args, void *), 16, false, 16, '0');
            break;
        case '%':
            put_char('%');
            break;
        case '\0':                             /* format ended after '%' */
            p--;
            break;
        default:                               /* unknown: print it as-is */
            put_char('%');
            put_char(*p);
            break;
        }
    }

    printing_to = TO_OUTPUT;
    lock_release(&print_lock);
}

bool print_busy(void) {
    return __atomic_load_n(&print_lock.locked, __ATOMIC_ACQUIRE) != 0;
}
