/* /etc/services as init (user/services/init.c) uses it: what each line says, and
   which service comes before which. It starts nothing itself.

   One line: NAME = WHEN [OPTIONS] PROGRAM [ARGUMENTS]
     WHEN  boot           start it with the machine
           desktop        the same, but not in recovery mode
           manual         only when `service start NAME` asks, or one that needs it
     needs=A,B            it runs only while these are ready, and starts them
     after=A,B            if these start too, it lets them go first
     ready=start          it is ready as soon as it runs (if nothing is said)
     ready=tell           when it calls service_ready (service.h)
     ready=end            when it has ended with exit code 0: a job, done once
     within=SECONDS       it has failed if it is not ready by then (15)      */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_SERVICES 12             /* a program may have 16 children */

enum service_when { WHEN_BOOT, WHEN_DESKTOP, WHEN_MANUAL };
enum service_ready { READY_START, READY_TELL, READY_END };

/* Sets of services are bits: 1 << its place in the list. */
struct service_line {
    char name[32];
    enum service_when when;
    enum service_ready ready;
    int within;                     /* seconds */
    char command[128];
    char needs_names[96], after_names[96];
    /* From service_list_order: */
    uint32_t needs, after;          /* as the line says, without what cannot be */
    uint32_t needs_all;             /* and what those need, and so on */
    uint32_t before;                /* all that comes before it, needed or not */
    bool broken;                    /* it needs itself, or what is not there: it cannot start */
};

struct service_list {
    struct service_line lines[MAX_SERVICES];
    int count;
};

/* Add one line of the file. NULL, or what is wrong with it; then it is not added.
   Empty lines and comments are fine, and add nothing. */
const char *service_list_add(struct service_list *list, const char *line);

/* After the last line: work out the order. `complain` hears of every name
   and every circle that is wrong. */
void service_list_order(struct service_list *list, void (*complain)(const char *name, const char *what));

int service_list_find(const struct service_list *list, const char *name);   /* or -1 */
const char *service_when_name(enum service_when when);
