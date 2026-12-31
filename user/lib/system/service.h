/* Between /bin/init and other programs. A service tells init that it is
   ready (service_ready, below). Others ask init to do something: start and
   stop services, restart the machine or switch it off. For that it listens
   on INIT_CHANNEL and answers root only, except for the list. Every message,
   both ways, is one struct init_message. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define INIT_CHANNEL "/init"

enum init_message_type {
    INIT_LIST = 1,          /* gives an INIT_LINE for each service, then INIT_DONE */
    INIT_START_SERVICE,     /* name; text: one more argument for it, or "":
                               answered when it is ready, or cannot be         */
    INIT_STOP_SERVICE,      /* name: answered when it has ended                    */
    INIT_RESTART_MACHINE,   /* these two are answered before it starts on them     */
    INIT_POWER_OFF,
    INIT_RELOAD,            /* read /etc/services again                            */
    INIT_SLEEP,             /* the machine sleeps until somebody wakes it: answered
                               before that, as above                               */

    INIT_LINE = 100,        /* text */
    INIT_DONE,              /* error: an errno value, or 0; text: why, or "" */
};

struct init_message {
    int32_t type;
    int32_t error;
    char name[32];
    char text[88];
};

/* Send one request and wait for the answer. Each line of it goes to `line`
   (which may be NULL), and so does why it failed, if init says more than
   errno. 0, or -1 with errno: ECONNREFUSED if init does not run, EPERM if we
   are not root, ENOENT for a service it does not know. */
int init_request(enum init_message_type type, const char *name, const char *text,
                 void (*line)(const char *text));

/* For a service with ready=tell in /etc/services: call it once, when others
   can use it. Does nothing in a program that init does not wait for. */
void service_ready(void);
#define SERVICE_READY_FD "SERVICE_READY_FD"     /* in its environment: where to tell init */
