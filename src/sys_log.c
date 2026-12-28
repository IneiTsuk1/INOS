/* System calls for the system log (log.h): log_write and log_read. */
#include "syscall_internal.h"
#include "caps.h"
#include "heap.h"
#include "log.h"
#include "print.h"
#include "string.h"
#include "thread.h"

#define MESSAGE_FIRST_SIZE 32           /* the first versions of struct log_message */
#define QUERY_FIRST_SIZE   32           /* and struct log_query */
#define READ_MAX   16384                /* the most that one log_read gives */
#define FIRST_USER 1000                 /* people's accounts start here (user/adduser.c); */
#define NOBODY     65534                /* and nobody is what services without rights run as */

_Static_assert(READ_MAX >= LOG_RECORD_MAX, "one record always fits");

/* log_write(message): add one message to the log. */
int64_t sys_log_write(struct interrupt_frame *f) {
    struct thread *p = process_current();
    struct log_message m;
    char topic[LOG_NAME_MAX] = "", text[LOG_TEXT_MAX];
    int64_t error = copy_struct_from_user(&m, sizeof(m), MESSAGE_FIRST_SIZE, ARG1);
    if (error) return error;
    if (m.level > LOG_ERROR || (m.flags & ~(uint32_t)LOG_PRIVATE)) return -EINVAL;
    if (m.length == 0 || m.length > LOG_TEXT_MAX) return -EINVAL;
    if (m.topic && (error = copy_string_from_user(topic, m.topic, sizeof(topic))) != 0) return error;
    if (!copy_from_user(text, m.text, m.length)) return -EFAULT;
    log_clean(text, m.length);
    /* The program does not say who it is: we do. */
    struct log_origin who = { p->id, p->uid, p->name };
    if (!log_add(&who, &p->log_limit, (int)m.level, m.flags, topic, text, m.length)) return -EAGAIN;
    if (m.level >= LOG_WARNING && !(m.flags & LOG_PRIVATE)) print_logged(p->name, text, m.length);
    return 0;
}

struct reader {
    int32_t pid;
    uint32_t uid;
    bool everything, own;               /* all there is; what its user's programs said */
};

/* The system's messages are for everyone, a user's own only for them: with
   the same rights as for files, so an app that may not read its user's files
   does not read what their other programs say either. */
static bool may_see(const struct log_record *r, const void *context) {
    const struct reader *me = context;
    if (me->everything || r->pid == me->pid) return true;
    if (me->own && r->uid == me->uid && r->uid != 0) return true;
    return !(r->flags & LOG_PRIVATE) && (r->uid < FIRST_USER || r->uid == NOBODY);
}

/* log_read(query): the messages from number query->from on, as many as fit.
   Returns how many bytes of struct log_records it gave; 0: there are no more. It
   never waits. */
int64_t sys_log_read(struct interrupt_frame *f) {
    struct thread *p = process_current();
    struct log_query q;
    int64_t error = copy_struct_from_user(&q, sizeof(q), QUERY_FIRST_SIZE, ARG1);
    if (error) return error;
    if (q.room < LOG_RECORD_MAX || q.level > LOG_ERROR) return -EINVAL;
    size_t room = q.room < READ_MAX ? q.room : READ_MAX;
    bool may_read = !(p->denied & DENY_READ), lost;
    struct reader me = { p->id, p->euid, may_read && (caps_of(p) & (CAP_FILES | CAP_READ_FILES)), may_read };
    char *records = kmalloc(room);
    if (records == NULL) return -ENOMEM;
    size_t n = log_collect(records, room, &q.from, q.level, may_see, &me, &lost);
    q.lost = lost;
    error = copy_to_user(q.buffer, records, n) ? 0 : -EFAULT;
    kfree(records);
    if (!error) error = copy_struct_to_user(ARG1, &q, sizeof(q), QUERY_FIRST_SIZE);
    return error ? error : (int64_t)n;
}
