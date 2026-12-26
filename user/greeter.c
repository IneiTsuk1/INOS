/* greeter: the login screen's window. The session manager runs it as root,
   to check the password, on a display server of its own. It ends when
   someone may log in, with their name on its standard output, or with
   another choice (session.h). */
#include "libc.h"
#include "account.h"
#include "caps.h"
#include "session.h"
#include "ui.h"

#define W 340
#define H 214

int main(void) {
    struct ui ui;
    struct ui_widget welcome = UI_LABEL_INIT("Welcome to INOS");
    struct ui_widget user_label = UI_LABEL_INIT("User name"), password_label = UI_LABEL_INIT("Password");
    struct ui_widget user = UI_TEXTBOX_INIT, password = UI_TEXTBOX_INIT;
    struct ui_widget message = UI_LABEL_INIT("");
    struct ui_widget log_in = UI_BUTTON_INIT("Log in"), restart = UI_BUTTON_INIT("Restart"),
                     off = UI_BUTTON_INIT("Shut down");
    if (geteuid() != 0) {
        fprintf(stderr, "greeter: only the session manager runs this\n");
        return 1;
    }
    /* To read /etc/shadow, and to come first at the display server. */
    caps_limit(CAP_READ_FILES | CAP_DISPLAY);
    unsetenv("HOME");                           /* everyone's theme, not root's own */
    if (ui_open(&ui, "Log in", W, H, 0) < 0) {
        fprintf(stderr, "greeter: cannot open a window: %s\n", strerror(errno));
        return 1;
    }
    password.secret = true;
    struct { struct ui_widget *widget; int x, y, w, h; } places[] = {
        { &welcome, 16, 12, 300, 20 },
        { &user_label, 16, 46, 80, 26 },     { &user, 106, 46, 218, 26 },
        { &password_label, 16, 82, 80, 26 }, { &password, 106, 82, 218, 26 },
        { &message, 16, 118, 308, 20 },
        { &log_in, 224, 170, 100, 28 },      { &restart, 16, 170, 90, 28 }, { &off, 116, 170, 96, 28 },
    };
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        ui_add(&ui, places[i].widget);
        ui_place(places[i].widget, places[i].x, places[i].y, places[i].w, places[i].h);
    }
    ui_focus(&ui, &user);
    ui_draw(&ui);
    for (;;) {
        struct ui_action a = ui_wait(&ui, 60000);
        if (a.kind == UI_CLOSED) return 1;      /* the display server ended */
        if (a.kind == UI_CLICKED && a.widget == &restart) return SESSION_RESTART;
        if (a.kind == UI_CLICKED && a.widget == &off) return SESSION_SHUT_DOWN;
        if (a.kind == UI_ENTERED && a.widget == &user) {
            ui_focus(&ui, &password);
            continue;
        }
        bool go = (a.kind == UI_ENTERED && a.widget == &password) || (a.kind == UI_CLICKED && a.widget == &log_in);
        if (!go) continue;
        message.label = "Checking...";
        ui_redraw(&ui, &message);
        /* The same words whatever was wrong: a guesser learns nothing. */
        bool ok = account_check(user.text, password.text);
        memset(password.text, 0, sizeof(password.text));
        ui_text_set(&password, "");
        if (ok && getpwnam(user.text)) {
            fputs(user.text, stdout);
            fflush(stdout);
            return SESSION_DONE;
        }
        message.label = "That user name or password is wrong.";
        ui_focus(&ui, &password);
        ui_draw(&ui);
    }
}
