/* The system log (docs/logging.md): one place where programs, services and the
   kernel say what happens. The kernel adds who said it and when; logd keeps it
   in /var/log; `logs` and the Log Viewer show it.

       log_info("Listening on port %d", port);
       log_warning("%s: %s: using the defaults", path, strerror(errno));
       log_about("disk", LOG_ERROR, 0, "%s is full", name);

   Levels: LOG_DEBUG (only of use to who looks for a mistake), LOG_INFO,
   LOG_WARNING (it goes on, but somebody may want to know), LOG_ERROR (something
   did not work). One message is one line, without a '\n', and at most
   LOG_TEXT_MAX bytes: the rest is cut off. Never put a password in one.

   None of these fails in a way that a program needs to look at, and errno stays
   as it was. More than 500 messages in 10 seconds are left out.

   What a service or a desktop program prints goes into the log too: standard
   output as LOG_INFO, standard error as LOG_WARNING. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "inos/abi.h"

void log_debug(const char *format, ...) __attribute__((format(printf, 1, 2)));
void log_info(const char *format, ...) __attribute__((format(printf, 1, 2)));
void log_warning(const char *format, ...) __attribute__((format(printf, 1, 2)));
void log_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* The same, with what it is about (a word of up to 15 characters, or NULL), and
   flags: LOG_PRIVATE is for what other users must not read. */
void log_about(const char *topic, int level, int flags, const char *format, ...)
    __attribute__((format(printf, 4, 5)));

/* "debug", "info", "warning", "error"; and back, or -1. */
const char *log_level_name(int level);
int log_level_from(const char *name);

/* ---- Reading ----

   What this program may see: the system's messages (the kernel's, and those of
   services), its user's own, and for root everything.

       struct log_reader r = { .from = 1 };
       struct log_entry e;
       while (log_next(&r, &e)) puts(e.text);

   False: there are no more now. Later there may be, so ask again then. */
struct log_entry {
    int64_t ms;                     /* CLOCK_REALTIME, in milliseconds */
    int level, flags;
    int pid;                        /* 0: the kernel */
    unsigned uid;
    char program[LOG_NAME_MAX], topic[LOG_NAME_MAX];
    char text[LOG_TEXT_MAX + 1];
};

struct log_reader {
    uint64_t from;                  /* the number of the next message; 1: from the start */
    bool lost;                      /* some were gone before we read them. Set it back yourself */
    size_t at, length;
    char buffer[8192] __attribute__((aligned(8)));
};

bool log_next(struct log_reader *r, struct log_entry *out);

/* When this machine started, in the same milliseconds: before its first message. */
int64_t log_start_ms(void);

/* ---- What logd keeps ----

   LOG_DIR has a file for the system's messages, which everyone may read, one for
   each user, which only they may, and one for what only root may see. A line is
       2026-12-28 15:17:14.123 warning httpd 12 65534 - the text
   (date, time, level, program, process, user, topic or "-"). When a file is big,
   it gets the name FILE.old, and a new one starts. */
#define LOG_DIR      "/var/log"
#define LOG_SYSTEM   LOG_DIR "/system.log"
#define LOG_HIDDEN   LOG_DIR "/private.log"
#define LOG_LINE_MAX (LOG_TEXT_MAX + 128)

/* The file that a message goes to. */
void log_file_for(const struct log_entry *e, char *out, size_t size);
/* A message as such a line, with its '\n'; and back. False: that is not one. */
int log_format(const struct log_entry *e, char *out, size_t size);
bool log_parse(const char *line, struct log_entry *out);
/* Every kept message that we may read and that is from before `before_ms`, by
   time; as `each` returns false, it stops. -1: there is nothing to read. */
int log_kept(int64_t before_ms, bool (*each)(const struct log_entry *e, void *context), void *context);
