/* Log Viewer: the messages it has, and which of them it shows (messages.c). */
#pragma once
#include "libc.h"
#include "log.h"

struct message {
    int64_t ms;
    int level, pid;
    unsigned uid;
    char program[LOG_NAME_MAX], topic[LOG_NAME_MAX];
    char *text;
};

/* Whose messages to show. */
enum whose { EVERYBODYS, KERNELS, SERVICES, PROGRAMS };

struct filter {
    int level;                          /* this one and worse */
    enum whose whose;
    const char *text;                   /* in the message, the program's name or the topic; or "" */
    int pid;                            /* only this process; or -1 */
    char program[LOG_NAME_MAX];         /* only this program; or "" */
};

/* What is shown: messages_at(0) is the oldest. */
extern int messages_shown, messages_warnings, messages_errors;
const struct message *messages_at(int i);

/* Read all there is, with what was kept from before the machine started if
   `earlier`; false: there is no memory. Then what is new: how many. */
bool messages_load(bool earlier);
int messages_new(void);
/* Choose again what is shown. */
void messages_filter(const struct filter *f);

enum whose message_whose(const struct message *m);

/* "15:17:14", with the day in front if that is not today. */
void message_time(const struct message *m, char *out, size_t size);
/* All of it on one line, to copy. */
int message_line(const struct message *m, char *out, size_t size);
