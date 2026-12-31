/* The kernel's side of the system log (kernel/core/log.c, and how print.c fills it). */
#include "unit.h"
#include "kernel_stubs.h"
#include "lock.h"
#include "log.h"
#include "print.h"
#include "string.h"
#include "thread.h"

static _Alignas(8) char buffer[512 * 1024];

static bool everyone(const struct log_record *r, const void *context) {
    (void)r;
    (void)context;
    return true;
}

static bool only_kernel(const struct log_record *r, const void *context) {
    (void)context;
    return r->flags & LOG_KERNEL;
}

/* The records from `from` on. */
static size_t length;
static const struct log_record *read_from(uint64_t from) {
    bool lost;
    length = log_collect(buffer, sizeof(buffer), &from, LOG_DEBUG, everyone, NULL, &lost);
    return length ? (const struct log_record *)buffer : NULL;
}

static uint64_t log_end(void) {
    uint64_t from = 1;
    bool lost;
    log_collect(buffer, sizeof(buffer), &from, LOG_DEBUG, everyone, NULL, &lost);
    return from;
}

static const char *text_of(const struct log_record *r) {
    return r ? (const char *)r + r->text_at : NULL;
}

/* What a line of the kernel becomes. */
static const struct log_record *kernel_line(const struct log_origin *program, const char *line) {
    uint64_t end = log_end();
    log_kernel_line(program, LOG_INFO, line, strlen(line));
    return read_from(end);
}

TEST(log_topics) {
    tsc_per_ms = 1000000;
    const struct log_record *r = kernel_line(NULL, "xhci: 2 ports");
    CHECK_TEXT(r->topic, "xhci");
    CHECK_TEXT(text_of(r), "2 ports");
    CHECK_TEXT(r->program, "kernel");
    CHECK_INT(r->pid, 0);
    CHECK_INT(r->flags, LOG_KERNEL);
    CHECK_INT(r->size % 8, 0);
    r = kernel_line(NULL, "  [ACPI]   Tables found ");
    CHECK_TEXT(r->topic, "acpi");
    CHECK_TEXT(text_of(r), "Tables found");
    r = kernel_line(NULL, "Two words: no topic");
    CHECK_TEXT(r->topic, "");
    CHECK_TEXT(text_of(r), "Two words: no topic");
    CHECK_TEXT(kernel_line(NULL, "alongnamethatisnotone: x")->topic, "");
    CHECK_TEXT(kernel_line(NULL, "[open")->topic, "");
    CHECK_TEXT(kernel_line(NULL, "12:30")->topic, "");
    CHECK(kernel_line(NULL, "   ") == NULL);
}

TEST(log_origins) {
    struct log_origin crash = { 22, 1000, "crash" };
    const struct log_record *r = kernel_line(&crash, "[user] it read address 0");
    CHECK_TEXT(r->program, "crash");
    CHECK_INT(r->pid, 22);
    CHECK_INT(r->uid, 1000);
    r = kernel_line(&crash, "[disk] a read failed");        /* not its fault */
    CHECK_TEXT(r->program, "kernel");
    CHECK_INT(r->uid, 0);
    uint64_t end = log_end();
    struct log_origin httpd = { 7, 65534, "httpd" };
    struct log_limit limit = { 0 };
    log_program_line(&httpd, &limit, LOG_INFO, "httpd: port 80", 14);
    r = read_from(end);
    CHECK_TEXT(text_of(r), "port 80");
    CHECK_INT(r->flags, 0);
}

TEST(log_private_addresses) {
    CHECK(kernel_line(NULL, "at ffffffff80012345 in main")->flags & LOG_PRIVATE);
    CHECK(kernel_line(NULL, "at 0xFFFF800000100000")->flags & LOG_PRIVATE);
    CHECK(!(kernel_line(NULL, "at 0x0000000000401000")->flags & LOG_PRIVATE));
    CHECK(!(kernel_line(NULL, "at ffffffff")->flags & LOG_PRIVATE));
}

TEST(log_long_text) {
    char text[LOG_TEXT_MAX + 2];
    memset(text, 'a', sizeof(text));
    text[LOG_TEXT_MAX - 1] = (char)0xC3;            /* a character of two bytes across the end */
    text[LOG_TEXT_MAX] = (char)0xA4;
    struct log_origin who = { 3, 0, "a name that is far too long" };
    uint64_t end = log_end();
    CHECK(log_add(&who, NULL, LOG_INFO, 0, "topic", text, sizeof(text)));
    const struct log_record *r = read_from(end);
    CHECK_INT(r->length, LOG_TEXT_MAX - 1);
    CHECK_INT(strlen(text_of(r)), LOG_TEXT_MAX - 1);
    CHECK(r->size <= LOG_RECORD_MAX);
    CHECK_TEXT(r->program, "a_name_that_is_");
}

TEST(log_limit) {
    struct log_origin who = { 5, 1000, "chatter" };
    struct log_limit limit = { 0 };
    uint64_t end = log_end();
    int taken = 0;
    tsc_per_ms = 1000000000;                        /* so that it is all in one period */
    for (int i = 0; i < LOG_LIMIT_COUNT + 30; i++) taken += log_add(&who, &limit, LOG_INFO, 0, NULL, "again", 5);
    CHECK_INT(taken, LOG_LIMIT_COUNT);
    CHECK_INT(limit.left_out, 30);
    limit.since -= (LOG_LIMIT_MS + 1) * tsc_per_ms;
    CHECK(log_add(&who, &limit, LOG_INFO, 0, NULL, "once more", 9));
    tsc_per_ms = 1000000;
    bool told = false;
    read_from(end);
    for (size_t at = 0; at < length; ) {
        const struct log_record *r = (const void *)(buffer + at);
        told = told || strcmp(text_of(r), "30 messages were left out: too many at once") == 0;
        at += r->size;
    }
    CHECK(told);
}

/* A program that writes for ever pushes out only what programs said. */
TEST(log_rings) {
    static const struct log_origin who = { 9, 1000, "flood" };
    char text[LOG_TEXT_MAX];
    kernel_line(NULL, "boot: the first words");
    uint64_t start = log_end();
    for (int i = 0; i < 20000; i++) {
        size_t n = (size_t)(unit_random() % LOG_TEXT_MAX) + 1;
        memset(text, 'a' + i % 26, n);
        log_add(&who, NULL, LOG_INFO, 0, NULL, text, n);
    }
    uint64_t from = 1, last = 0;
    bool lost, whole = true, kernel_there = false;
    size_t n = log_collect(buffer, sizeof(buffer), &from, LOG_DEBUG, everyone, NULL, &lost);
    CHECK(lost);
    CHECK_INT(from, start + 20000);
    for (size_t at = 0; at < n; ) {
        const struct log_record *r = (const void *)(buffer + at);
        const char *t = text_of(r);
        whole = whole && r->number > last && strlen(t) == r->length;
        if (r->pid == 9) for (uint32_t i = 1; i < r->length; i++) whole = whole && t[i] == t[0];
        kernel_there = kernel_there || strcmp(t, "the first words") == 0;
        last = r->number;
        at += r->size;
    }
    CHECK(whole);
    CHECK(kernel_there);
    /* In pieces it is the same, and a filter gets past what it leaves out. */
    from = 1;
    size_t all = 0, piece;
    while ((piece = log_collect(buffer, LOG_RECORD_MAX, &from, LOG_DEBUG, everyone, NULL, &lost)) > 0) all += piece;
    CHECK_INT(all, n);
    from = start;
    CHECK_INT(log_collect(buffer, sizeof(buffer), &from, LOG_DEBUG, only_kernel, NULL, &lost), 0);
    CHECK_INT(from, start + 20000);
    from = start;
    CHECK_INT(log_collect(buffer, sizeof(buffer), &from, LOG_ERROR, everyone, NULL, &lost), 0);
}

TEST(log_printed) {
    uint64_t end = log_end();
    kprintf("usb: a ");
    kprintf("stick\n");
    const struct log_record *r = read_from(end);
    CHECK_TEXT(r->topic, "usb");
    CHECK_TEXT(text_of(r), "a stick");
    CHECK_INT(r->level, LOG_INFO);
    end = log_end();
    kprintf_error("usb: it is gone\n");
    CHECK_INT(read_from(end)->level, LOG_ERROR);
    end = log_end();
    klog(LOG_WARNING, "power", "%d %%", 5);
    r = read_from(end);
    CHECK_INT(r->level, LOG_WARNING);
    CHECK_TEXT(text_of(r), "5 %");
    stub_forget_printed();
    end = log_end();
    klog(LOG_DEBUG, "power", "quiet");
    CHECK_TEXT(text_of(read_from(end)), "quiet");
    CHECK_TEXT(stub_printed, "");
    /* The shell's answers are not for the log, but "[topic]" always is. */
    thread_current()->answers_person = true;
    end = log_end();
    kprintf("Type help\n");
    CHECK(read_from(end) == NULL);
    kprintf("[disk] a read failed\n");
    CHECK_TEXT(read_from(end)->topic, "disk");
    thread_current()->answers_person = false;
}
