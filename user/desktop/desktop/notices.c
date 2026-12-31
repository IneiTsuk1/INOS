/* Notifications: what programs, or we, want the user to know. We only keep
   the newest few. /bin/toast shows each for a moment, and /bin/quick lists
   them (panels). */
#include "desktop.h"
#include "apps.h"

#define MOST 20
#define MOST_OF_ONE 5              /* of one app that we do not trust: it cannot push the others out */

struct notice {
    int id;
    int64_t at;
    pid_t from;                     /* 0: us */
    char app[APP_NAME_MAX];         /* such an app's name, or "" */
    char text[DISPLAY_TEXT_MAX];    /* as in DISPLAY_NOTIFY */
};
static struct notice notices[MOST];     /* the newest first */
static int count, next_id = 1, seen_id;

/* Its oldest goes when it has as many as it may. */
static void make_room(const char *app) {
    int of_it = 0;
    for (int i = 0; i < count; i++) {
        if (strcmp(notices[i].app, app) != 0 || ++of_it < MOST_OF_ONE) continue;
        memmove(&notices[i], &notices[i + 1], (size_t)(--count - i) * sizeof(notices[0]));
        return;
    }
}

void notice_add(pid_t from, const char *app, const char *text) {
    if (login_screen) return;
    if (app) make_room(app);
    if (count == MOST) count--;
    memmove(notices + 1, notices, (size_t)count++ * sizeof(notices[0]));
    struct notice *n = &notices[0];
    *n = (struct notice){ .id = next_id++, .at = now_us(), .from = from };
    if (app) snprintf(n->app, sizeof(n->app), "%s", app);
    memcpy(n->text, text, sizeof(n->text));
    n->text[NOTICE_TEXT_AT - 1] = n->text[NOTICE_ICON_AT - 1] = n->text[DISPLAY_TEXT_MAX - 1] = '\0';
    windows_changed();
}

void show_notice(const char *format, ...) {
    char text[DISPLAY_TEXT_MAX] = "Desktop";
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text + NOTICE_TEXT_AT, NOTICE_ICON_AT - NOTICE_TEXT_AT, format, arguments);
    va_end(arguments);
    strcpy(text + NOTICE_ICON_AT, "inos");
    fprintf(stderr, "desktop: %s\n", text + NOTICE_TEXT_AT);
    notice_add(0, NULL, text);
}

bool notice_get(int number, struct display_message *out) {
    if (number >= count) return false;
    const struct notice *n = &notices[number];
    *out = (struct display_message){ .type = DISPLAY_LINE, .id = n->id, .x = (int)((now_us() - n->at) / 1000000) };
    memcpy(out->text, n->text, sizeof(out->text));
    return true;
}

bool notice_dismiss(int id, bool show) {
    int left = 0;
    pid_t from = 0;
    for (int i = 0; i < count; i++) {
        if (id == 0) continue;
        if (notices[i].id == id) from = notices[i].from;
        else notices[left++] = notices[i];
    }
    if (id && left == count) return false;
    count = left;
    windows_changed();
    struct window *of = NULL;
    for (struct window *w = bottom; w && from; w = w->next) {
        struct channel_peer who;
        if (channel_peer(w->channel, &who) == 0 && who.pid == from) of = w;
    }
    if (show && of) show_window(of);
    return true;
}

bool notices_unseen(void) {
    return count > 0 && notices[0].id > seen_id;
}

void notices_seen(void) {
    seen_id = next_id - 1;
}
