/* See power.h. */
#include "power.h"
#include "display_protocol.h"
#include "libc.h"
#include "service.h"
#include "session.h"

int power_request(enum power what) {
    static const int codes[] = { SESSION_DONE, SESSION_RESTART, SESSION_SHUT_DOWN, SESSION_SLEEP };
    static const enum init_message_type requests[] = { 0, INIT_RESTART_MACHINE, INIT_POWER_OFF, INIT_SLEEP };
    if (what < POWER_LOG_OUT || what > POWER_SLEEP) {
        errno = EINVAL;
        return -1;
    }
    struct display_message m = { .type = DISPLAY_SESSION, .key = codes[what] };
    if (desktop_ask(&m) == 0) return 0;
    if (errno != ECONNREFUSED || what == POWER_LOG_OUT) return -1;
    return init_request(requests[what], "", "", NULL);
}
