/* What programs and users are called: see monitor.h. */
#include "monitor.h"
#include "apps.h"
#include "pwd.h"

#define MOST_APPS 64

static struct app apps[MOST_APPS];
static int app_count;

void names_read(void) {
    snprintf(apps[0].label, sizeof(apps[0].label), "Clock");    /* the launcher has it without a list, too */
    snprintf(apps[0].icon, sizeof(apps[0].icon), "clock");
    app_count = 1 + apps_load("/etc/desktop.menu", apps + 1, MOST_APPS - 1);
    app_count = apps_add_installed(apps, app_count, MOST_APPS);
}

/* An app's icon has the app's short name, and so has its program. */
const struct app *names_app(const struct task *t) {
    for (int i = 0; i < app_count && !t->kernel; i++) if (strcmp(apps[i].icon, t->name) == 0) return &apps[i];
    return NULL;
}

const char *user_name(unsigned uid) {
    static struct { unsigned uid; char name[32]; } known[16];   /* it is asked for each row, each second */
    static int count;
    for (int i = 0; i < count; i++) if (known[i].uid == uid) return known[i].name;
    const struct passwd *who = getpwuid(uid);
    int i = count < 16 ? count++ : 15;
    known[i].uid = uid;
    if (who) snprintf(known[i].name, sizeof(known[i].name), "%s", who->pw_name);
    else snprintf(known[i].name, sizeof(known[i].name), "user %u", uid);
    return known[i].name;
}
