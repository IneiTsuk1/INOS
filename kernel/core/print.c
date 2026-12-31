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
#include "klog.h"
#include "log.h"

/* One kprintf at a time, so lines from different threads do not mix. */
static struct lock print_lock;
LOCK_STATS(print, &print_lock, "print");

/* The captures going on now, the newest first. Guarded by print_lock. */
static struct print_capture *captures;

/* What the kvprintf running now prints: set while holding print_lock. */
enum stream { TO_OUTPUT, TO_ERRORS, TO_SCREEN };
static enum stream printing_to;
/* The capture whose output it added to, if any: is it time to call ready? */
static struct print_capture *printed_into;

/* ---- The system log ------------------------------------------------------------- */

/* The line that is being printed, for the log (log.h). Guarded by print_lock. */
static struct {
    char text[LOG_TEXT_MAX];
    size_t length;
    struct thread *thread;      /* only compared, never followed */
    bool program;               /* a program's own words, not the kernel's */
    int level;
    struct log_origin who;      /* whose thread printed it; pid 0: no program's */
    char name[LOG_NAME_MAX];
} line;
static bool logging;            /* what is printed now is for the log */

/* `limit`: how much the program may say, if it is the one that runs now. */
static void line_end(struct log_limit *limit) {
    if (line.program) log_program_line(&line.who, limit, line.level, line.text, line.length);
    else log_kernel_line(line.who.pid ? &line.who : NULL, line.level, line.text, line.length);
    line.length = 0;
}

/* Something is printed now. If the line before has no end yet, and is
   somebody else's or of another kind, it stays without one. */
static void line_start(bool program, int level) {
    struct thread *t = thread_current(), *p = t ? thread_process(t) : NULL;
    if (line.length > 0) {
        if (line.thread == t && line.program == program && line.level == level) return;
        line_end(NULL);
    }
    line.thread = t;
    line.program = program;
    line.level = level;
    line.who = (struct log_origin){ .program = line.name };
    line.name[0] = '\0';
    if (p == NULL || p->address_space == 0) return;
    line.who.pid = p->id;
    line.who.uid = p->uid;
    memcpy(line.name, p->name, sizeof(line.name));
}

static void line_char(char c) {
    struct log_limit *limit = line.program ? &process_current()->log_limit : NULL;
    if (c == '\n') {
        line_end(limit);
        return;
    }
    if (line.length == sizeof(line.text)) line_end(limit);       /* the rest is a message of its own */
    line.text[line.length++] = (unsigned char)c < ' ' || c == 127 ? ' ' : c;
}

/* Is what the kernel prints with `format` a message for the log, or the shell's
   answer to somebody? "[topic] ..." always is one: a disk that fails while
   a command reads it belongs in the log. */
static bool is_message(const char *format) {
    const struct thread *t = thread_current();
    if (t == NULL || (!t->answers_person && t->shell_stage == NULL)) return true;
    while (*format == '\n') format++;
    return *format == '[';
}

/* `ready` is called for this much text, if no line ends before that. */
#define CAPTURE_READY 4096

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
    if (logging) line_char(c);
    /* A program the shell is running prints as if it were the shell, so
       "run cat x | wc" catches the program's output too. */
    if (t && t->prints_for) t = t->prints_for;
    for (struct print_capture *p = printing_to == TO_SCREEN ? NULL : captures; p; p = p->next) {
        struct captured *into = printing_to == TO_ERRORS ? p->errors : p->output;
        if (p->thread != t || into == NULL) continue;
        capture_char(into, c);
        if (printing_to == TO_OUTPUT) printed_into = p;
        return;
    }
    klog_putc(c);
    serial_putc(c);
    console_putc(c);
}

void print_capture_start(struct print_capture *c) {
    c->thread = thread_current();
    lock_acquire(&print_lock);
    c->next = captures;
    captures = c;
    lock_release(&print_lock);
}

void print_capture_stop(struct print_capture *c) {
    lock_acquire(&print_lock);
    for (struct print_capture **link = &captures; *link; link = &(*link)->next) {
        if (*link == c) {
            *link = c->next;
            break;
        }
    }
    lock_release(&print_lock);
}

struct captured print_capture_take(struct print_capture *c) {
    lock_acquire(&print_lock);
    struct captured taken = *c->output;
    *c->output = (struct captured){ NULL, 0, 0 };
    lock_release(&print_lock);
    return taken;
}

/* May the running thread sleep now? Not in an interrupt or with a spinlock
   (interrupts are off then), nor with a mutex that others may wait for. */
static bool may_sleep(void) {
    uint64_t flags = interrupts_off();
    interrupts_restore(flags);
    return (flags & 0x200) != 0 && thread_current()->mutexes_held == 0;    /* bit 9: IF */
}

/* Finish printing: let go of print_lock, then tell the capture that was
   printed into, if it is this thread's own, that there is text to pass on. */
static void end_printing(void) {
    struct print_capture *p = printed_into;
    bool ready = p && p->ready && p->thread == thread_current() && p->output->length > 0 &&
                 (p->output->length >= CAPTURE_READY || p->output->data[p->output->length - 1] == '\n');
    printed_into = NULL;
    printing_to = TO_OUTPUT;
    logging = false;
    lock_release(&print_lock);
    if (ready && may_sleep()) p->ready(p);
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
    bool capturing = false;
    lock_acquire(&print_lock);
    for (struct print_capture *p = captures; p; p = p->next) {
        if (p->thread == thread_current() && p->output) capturing = true;
    }
    lock_release(&print_lock);
    return capturing;
}

static void put_string(void (*put)(char c), const char *s) {
    while (*s) put(*s++);
}

/* Print a number in base 10 or 16, padded to `width` with `pad`. */
static void put_number(void (*put)(char c), uint64_t value, int base, bool negative, int width, char pad) {
    char digits[24];
    int count = 0;
    do {
        digits[count++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value != 0);
    if (negative) digits[count++] = '-';
    while (count < width) {
        put(pad);
        width--;
    }
    while (count > 0) put(digits[--count]);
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
    /* A program that nobody at the shell waits for: a service, or the desktop
       and what it starts. (The shell's own commands print here too.) */
    const struct thread *t = thread_current();
    logging = t->address_space != 0 && t->prints_for == NULL;
    if (logging) line_start(true, error ? LOG_WARNING : LOG_INFO);
    for (size_t i = 0; i < length; i++) put_char(data[i]);
    end_printing();
}

void print_format(void (*put)(char c), const char *format, va_list args) {
    for (const char *p = format; *p != '\0'; p++) {
        if (*p != '%') {
            put(*p);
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
            put_string(put, s ? s : "(null)");
            break;
        }
        case 'c':
            put((char)va_arg(args, int));
            break;
        case 'd': {
            int64_t v = is_long ? va_arg(args, int64_t) : va_arg(args, int);
            uint64_t magnitude = v < 0 ? -(uint64_t)v : (uint64_t)v;
            put_number(put, magnitude, 10, v < 0, width, pad);
            break;
        }
        case 'u':
            put_number(put, is_long ? va_arg(args, uint64_t) : va_arg(args, unsigned), 10, false, width, pad);
            break;
        case 'x':
            put_number(put, is_long ? va_arg(args, uint64_t) : va_arg(args, unsigned), 16, false, width, pad);
            break;
        case 'p':
            put_string(put, "0x");
            put_number(put, (uint64_t)va_arg(args, void *), 16, false, 16, '0');
            break;
        case '%':
            put('%');
            break;
        case '\0':                             /* format ended after '%' */
            p--;
            break;
        default:                               /* unknown: print it as-is */
            put('%');
            put(*p);
            break;
        }
    }
}

static void kvprint(enum stream stream, const char *format, va_list args) {
    lock_acquire(&print_lock);
    printing_to = stream;
    logging = stream != TO_SCREEN && is_message(format);
    if (logging) line_start(false, stream == TO_ERRORS ? LOG_ERROR : LOG_INFO);
    print_format(put_char, format, args);
    end_printing();
}

static void put_on_console(char c) {
    klog_putc(c);
    serial_putc(c);
    console_putc(c);
}

static void put_logged(char c) {
    line_char(c);
    if (line.level > LOG_DEBUG) put_on_console(c);
}

void klog(int level, const char *topic, const char *format, ...) {
    va_list args;
    va_start(args, format);
    lock_acquire(&print_lock);
    line_start(false, level);
    /* Nothing catches this, whatever the thread that happens to run is doing. */
    put_string(put_logged, topic);
    put_string(put_logged, ": ");
    print_format(put_logged, format, args);
    put_logged('\n');
    lock_release(&print_lock);
    va_end(args);
}

void print_logged(const char *program, const char *text, size_t length) {
    lock_acquire(&print_lock);
    put_string(put_on_console, program);
    put_string(put_on_console, ": ");
    for (size_t i = 0; i < length; i++) put_on_console(text[i]);
    put_on_console('\n');
    lock_release(&print_lock);
}

bool print_busy(void) {
    return __atomic_load_n(&print_lock.locked, __ATOMIC_ACQUIRE) != 0;
}
