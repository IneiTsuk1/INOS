/* System Monitor's page about messages: the newest warnings and errors in the
   system log (docs/logging.md). All of the log is in the Log Viewer. */
#include "monitor.h"
#include "log.h"

static struct trouble newest[MOST_TROUBLES];    /* a ring */
static int found;                               /* ever */

int look_at_messages(void) {
    static struct log_reader reader = { .from = 1 };
    static struct log_entry e;
    while (log_next(&reader, &e)) {
        if (e.level < LOG_WARNING) continue;
        struct trouble *t = &newest[found++ % MOST_TROUBLES];
        time_t second = (time_t)(e.ms / 1000);
        struct tm at;
        gmtime_r(&second, &at);
        *t = (struct trouble){ .pid = e.pid, .error = e.level == LOG_ERROR };
        snprintf(t->text, sizeof(t->text), "%s", e.text);
        snprintf(t->when, sizeof(t->when), "%02d:%02d:%02d", at.tm_hour, at.tm_min, at.tm_sec);
        snprintf(t->from, sizeof(t->from), "%s", e.pid == 0 && e.topic[0] ? e.topic : e.program);
    }
    return found < MOST_TROUBLES ? found : MOST_TROUBLES;
}

int messages_found(void) {
    return found;
}

const struct trouble *trouble(int i) {
    return i >= 0 && i < found && i < MOST_TROUBLES ? &newest[(found - 1 - i) % MOST_TROUBLES] : NULL;
}

void open_log(int pid) {
    char number[16] = "";
    if (pid > 0) snprintf(number, sizeof(number), "%d", pid);
    pid_t child = fork();
    if (child == 0) {
        execl("/bin/app", "app", "run", "logviewer", number[0] ? number : (char *)NULL, (char *)NULL);
        _exit(127);
    }
}
