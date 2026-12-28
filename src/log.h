#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "inos/abi.h"

/* The system log (docs/logging.md): what the kernel, services and apps say about
   themselves, as records (struct log_record, inos/abi.h) in static memory. It
   needs no heap, so it works from the first message of the boot on. Programs
   write and read it with log_write and log_read (sys_log.c); logd keeps it on
   the disk. klog.h is something else: the bare text for the report of a panic.

   In the kernel, kprintf is enough: each line that is not an answer to somebody
   at the shell becomes a record (print.c). "xhci: ..." and "[disk] ..." say
   which part of the kernel it is about. klog says how bad it is, too. */

/* Say "topic: text" on the console, and log it. LOG_DEBUG is only logged. As
   kprintf, it may be called from an interrupt, but not from an NMI. Without
   a '\n' at the end. */
void klog(int level, const char *topic, const char *format, ...);

/* Who a record is from. */
struct log_origin {
    int32_t pid;                    /* 0: the kernel */
    uint32_t uid;
    const char *program;
};

/* How much one program has said lately: in struct thread, all 0 at first. */
struct log_limit {
    uint64_t since;                 /* TSC */
    uint32_t count, left_out;
};
#define LOG_LIMIT_COUNT 500         /* more than this */
#define LOG_LIMIT_MS    10000       /* in this time are left out */

/* Every other character than text becomes a space. */
void log_clean(char *text, size_t length);

/* Add a record. The text need not end with '\0'; what is longer than
   LOG_TEXT_MAX is cut off. A NULL `limit`: as many as it likes. False: it said
   too much, and this was left out. */
bool log_add(const struct log_origin *who, struct log_limit *limit, int level, uint32_t flags,
             const char *topic, const char *text, size_t length);

/* A line that was printed, by the kernel or by a program on its standard output or
   errors. Its start may say what it is about. `program` is whose thread the
   kernel ran on, for "[user] ..." lines; or NULL. */
void log_kernel_line(const struct log_origin *program, int level, const char *text, size_t length);
bool log_program_line(const struct log_origin *who, struct log_limit *limit, int level,
                      const char *text, size_t length);

/* Copy records from number *from on that are at least as bad as `level` and that
   `visible` lets through, oldest first, as many as fit in `room` bytes. *from
   becomes where to go on. *lost: some after *from are gone already. Returns the
   bytes. `visible` is called with a lock held. */
typedef bool (*log_visible)(const struct log_record *r, const void *context);
size_t log_collect(char *out, size_t room, uint64_t *from, uint32_t level, log_visible visible,
                   const void *context, bool *lost);
