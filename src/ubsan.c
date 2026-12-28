#include <stdbool.h>
#include <stdint.h>
#include "ubsan.h"

#ifndef INOS_UBSAN
int ubsan_list(void) { return 0; }
#else

#include "ksyms.h"
#include "panic.h"
#include "print.h"
#include "serial.h"

/* The checks can fail anywhere: in an interrupt, or while the print lock is
   held. So a report takes no lock and calls nothing that has checks of its
   own: it goes into a table, and straight to the serial port. */
#define UNCHECKED __attribute__((no_sanitize("undefined")))

/* What clang passes: where the operation is, and what it was about. */
struct place {
    const char *file;
    uint32_t line, column;
};

struct type {
    uint16_t kind, info;
    char name[];
};

struct pointer_data {               /* type_mismatch_v1 */
    struct place at;
    const struct type *type;
    uint8_t log_alignment;
    uint8_t access;
};

#define REPORTS 64
static struct report {
    const char *what, *file;
    uint32_t line, column;
    uint64_t caller;
} reports[REPORTS];
static int report_count;

UNCHECKED static void send_text(const char *s) {
    while (*s) serial_putc(*s++);
}

UNCHECKED static void send_number(uint32_t n) {
    char digits[10];
    int i = 0;
    do digits[i++] = (char)('0' + n % 10); while (n /= 10);
    while (i) serial_putc(digits[--i]);
}

/* Each place is reported the first time only: then its column is set to a
   number no place has. */
UNCHECKED static void report(struct place *at, const char *what, uint64_t caller) {
    uint32_t column = __atomic_exchange_n(&at->column, UINT32_MAX, __ATOMIC_RELAXED);
    if (column == UINT32_MAX) return;
    int i = __atomic_fetch_add(&report_count, 1, __ATOMIC_RELAXED);
    if (i < REPORTS) reports[i] = (struct report){ what, at->file, at->line, column, caller };
    send_text("\nubsan: ");
    send_text(at->file);
    serial_putc(':');
    send_number(at->line);
    serial_putc(':');
    send_number(column);
    send_text(": ");
    send_text(what);
    serial_putc('\n');
}

UNCHECKED int ubsan_list(void) {
    int count = __atomic_load_n(&report_count, __ATOMIC_RELAXED);
    kprintf("ubsan: %d places with undefined behaviour\n", count);
    for (int i = 0; i < count && i < REPORTS; i++) {
        uint64_t start, offset;
        const char *name = ksyms_lookup(reports[i].caller, &start, &offset);
        kprintf("ubsan: %s:%u:%u: %s, in %s\n", reports[i].file, reports[i].line, reports[i].column,
                reports[i].what, name ? name : "?");
    }
    return count;
}

/* The functions clang calls. Their names are its own; every data structure
   starts with the place. */
#define CALLER ((uint64_t)__builtin_return_address(0))
#define HANDLER(name, what, ...)                                    \
    void __ubsan_handle_##name(struct place *at, ##__VA_ARGS__);    \
    UNCHECKED void __ubsan_handle_##name(struct place *at, ##__VA_ARGS__) { report(at, what, CALLER); }

HANDLER(add_overflow, "an addition overflows")
HANDLER(sub_overflow, "a subtraction overflows")
HANDLER(mul_overflow, "a multiplication overflows")
HANDLER(negate_overflow, "a negation overflows")
HANDLER(divrem_overflow, "a division by 0, or one that overflows")
HANDLER(shift_out_of_bounds, "a shift by too much, or of a negative number")
HANDLER(out_of_bounds, "an index outside its array")
HANDLER(pointer_overflow, "pointer arithmetic overflows")
HANDLER(vla_bound_not_positive, "an array with no elements")
HANDLER(load_invalid_value, "a bool or enum with a value it cannot have")
HANDLER(nonnull_arg, "NULL for a parameter that may not be NULL")
HANDLER(invalid_builtin, "0 for a builtin that may not get 0")

void __ubsan_handle_type_mismatch_v1(struct pointer_data *data, uint64_t pointer);
UNCHECKED void __ubsan_handle_type_mismatch_v1(struct pointer_data *data, uint64_t pointer) {
    uint64_t alignment = 1ull << data->log_alignment;
    report(&data->at, pointer == 0 ? "a NULL pointer is used"
                      : pointer & (alignment - 1) ? "a misaligned pointer is used"
                                                  : "an object too small for its type", CALLER);
}

/* These two do not return: there is nothing to go on with. */
void __ubsan_handle_builtin_unreachable(struct place *at);
UNCHECKED void __ubsan_handle_builtin_unreachable(struct place *at) {
    report(at, "a place that cannot be reached was reached", CALLER);
    panic("undefined behaviour: a place that cannot be reached was reached (%s:%u)", at->file, at->line);
}

#endif
