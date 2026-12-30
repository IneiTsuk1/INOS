/* Settings, Accounts: who can log in, their passwords, and adding and removing people.
   The programs passwd, adduser and deluser do it, with root's password where they
   need that; none of it is decided here. */
#include "pages.h"
#include "account.h"
#include "admin.h"
#include "dialog.h"

#define MOST_PEOPLE  64
#define PASSWORD_MAX 127                /* what login and su read */
#define FULL_MAX     60
#define ESCAPE       27

struct person { char name[32], full[80]; uid_t id; };

static struct ui_widget own_card = UI_CARD_INIT("set-key", "Your password", "What you type to log in");
static struct ui_widget own = UI_BUTTON_INIT("Change...");
static struct ui_widget more_card = UI_CARD_INIT("set-add", "Add a person", "With files and settings of their own. It takes root's password");
static struct ui_widget more = UI_BUTTON_INIT("Add...");
static struct ui_widget list_title = UI_LABEL_INIT("Who can use this machine"), list = UI_ICONS_INIT(UI_VIEW_ROWS);
static struct ui_widget password = UI_BUTTON_INIT("Change password..."), less = UI_BUTTON_INIT("Remove...");

static struct person people[MOST_PEOPLE];
static char titles[MOST_PEOPLE][116];
static const char *lines[MOST_PEOPLE], *icons[MOST_PEOPLE], *notes[MOST_PEOPLE];

/* ---- The list ------------------------------------------------------------------------- */

static const struct person *chosen(void) {
    return list.selected >= 0 && list.selected < list.count ? &people[list.selected] : NULL;
}

static void show_chosen(void) {
    const struct person *p = chosen();
    password.disabled = p == NULL;
    less.disabled = p == NULL || !account_is_person(p->id) || p->id == getuid();
}

static void look(void) {
    char was[32] = "";
    int count = 0, now = -1;
    if (chosen()) strcpy(was, chosen()->name);
    setpwent();
    for (struct passwd *pw; count < MOST_PEOPLE && (pw = getpwent()) != NULL; ) {
        if (pw->pw_uid != 0 && !account_is_person(pw->pw_uid)) continue;
        struct person *p = &people[count];
        snprintf(p->name, sizeof(p->name), "%s", pw->pw_name);
        snprintf(p->full, sizeof(p->full), "%s", pw->pw_gecos);
        p->id = pw->pw_uid;
        if (p->full[0] && strcmp(p->full, p->name) != 0) snprintf(titles[count], sizeof(titles[0]), "%s (%s)", p->full, p->name);
        else snprintf(titles[count], sizeof(titles[0]), "%s", p->name);
        lines[count] = titles[count];
        icons[count] = p->id == 0 ? "settings" : "person";
        notes[count] = p->id == getuid() ? "You" : p->id == 0 ? "Looks after the machine" : "";
        if (was[0] ? strcmp(was, p->name) == 0 : p->id == getuid()) now = count;
        count++;
    }
    endpwent();
    ui_icons_set(&list, lines, icons, notes, NULL, count);
    ui_choose(&list, now);
    show_chosen();
}

/* ---- A form ----------------------------------------------------------------------------- */

#define FIELDS   4
#define FORM_W   400
#define LABEL_W  140
#define FIELD_H  28
#define MARGIN   16

struct field { const char *label; bool secret; char text[UI_TEXT_MAX]; };

/* Lines to fill in, until `wrong` finds nothing wrong (it says what, and which field), or
   the user has enough: false. `note` is what to say at first. */
static bool ask(struct ui *owner, const char *title, const char *yes, const char *note, struct field *fields, int count,
                const char *(*wrong)(const struct field *fields, int *which)) {
    struct ui ui;
    struct ui_widget labels[FIELDS], boxes[FIELDS], said = UI_LABEL_INIT(note);
    struct ui_widget ok = UI_BUTTON_INIT(yes), cancel = UI_BUTTON_INIT("Cancel");
    int low = MARGIN + count * (FIELD_H + 8), height = low + 2 * UI_LINE_H + 12 + 28 + MARGIN, which = 0;
    if (ui_open_dialog(&ui, owner, title, FORM_W, height, 0) < 0) return false;
    for (int i = 0; i < count; i++) {
        labels[i] = (struct ui_widget)UI_LABEL_INIT(fields[i].label);
        boxes[i] = (struct ui_widget)UI_TEXTBOX_INIT;
        boxes[i].secret = fields[i].secret;
        ui_text_set(&boxes[i], fields[i].text);
        ui_add(&ui, &labels[i]);
        ui_add(&ui, &boxes[i]);
        ui_place(&labels[i], MARGIN, MARGIN + i * (FIELD_H + 8), LABEL_W, FIELD_H);
        ui_place(&boxes[i], MARGIN + LABEL_W, MARGIN + i * (FIELD_H + 8), FORM_W - 2 * MARGIN - LABEL_W, FIELD_H);
    }
    ui_add(&ui, &said);
    ui_place(&said, MARGIN, low, FORM_W - 2 * MARGIN, 2 * UI_LINE_H);
    ui_add(&ui, &cancel);
    ui_add(&ui, &ok);
    ui_place(&cancel, FORM_W - MARGIN - 100 - 8 - 84, height - MARGIN - 28, 84, 28);
    ui_place(&ok, FORM_W - MARGIN - 100, height - MARGIN - 28, 100, 28);
    ui_focus(&ui, &boxes[0]);
    ui_draw(&ui);
    bool done = false, answer = false;
    while (!done) {
        struct ui_action a = ui_wait(&ui, 60000);
        if (a.kind == UI_CLOSED || (a.kind == UI_KEY && a.key == ESCAPE) || (a.kind == UI_CLICKED && a.widget == &cancel)) done = true;
        if (a.kind != UI_ENTERED && !(a.kind == UI_CLICKED && a.widget == &ok)) continue;
        for (int i = 0; i < count; i++) snprintf(fields[i].text, sizeof(fields[i].text), "%s", ui_text(&boxes[i]));
        said.label = wrong(fields, &which);
        if (said.label == NULL) {
            done = answer = true;
            continue;
        }
        if (fields[which].secret) ui_text_set(&boxes[which], "");       /* nobody can see what to correct */
        ui_focus(&ui, &boxes[which]);
        ui_draw(&ui);
    }
    ui_close(&ui);
    memset(boxes, 0, sizeof(boxes));                    /* the passwords */
    return answer;
}

/* The new password, and again, in fields `at` and the next. */
static const char *wrong_password(const struct field *f, int at, int *which) {
    *which = at;
    if (f[at].text[0] == '\0') return "Type a new password.";
    if (strlen(f[at].text) > PASSWORD_MAX) return "That password is too long.";
    *which = at + 1;
    return strcmp(f[at].text, f[at + 1].text) ? "The two passwords are not the same." : NULL;
}

/* What a program said, without the questions that it asked before. */
static const char *last_words(const char *said) {
    static const char question[] = "password: ";
    for (const char *p; (p = strstr(said, question)) != NULL; ) said = p + strlen(question);
    return said[0] ? said : "It did not work.";
}

/* ---- Passwords --------------------------------------------------------------------------- */

static const char *wrong_own(const struct field *f, int *which) {
    *which = 0;
    if (f[0].text[0] == '\0') return "Type the password that you have now.";
    return wrong_password(f, 1, which);
}

static const char *wrong_new(const struct field *f, int *which) {
    return wrong_password(f, 0, which);
}

/* One's own: passwd asks for the old one, and nobody needs root's. */
static void change_own(struct ui *ui) {
    struct field f[3] = { { "Password now", true, "" }, { "New password", true, "" }, { "New password again", true, "" } };
    char input[3 * UI_TEXT_MAX + 4], said[300];
    char *const program[] = { "/bin/passwd", NULL };
    for (const char *note = ""; ask(ui, "Change your password", "Change", note, f, 3, wrong_own); ) {
        snprintf(input, sizeof(input), "%s\n%s\n%s\n", f[0].text, f[1].text, f[2].text);
        int code = admin_program(program, input, said, sizeof(said));
        if (code == 0) {
            notify("Accounts", "Your password is changed.", "person");
            break;
        }
        if (strstr(said, "Authentication failure") == NULL) {
            dialog_message(ui, "Not changed", last_words(said));
            break;
        }
        note = "That is not the password that you have now.";
        f[0].text[0] = '\0';
    }
    memset(f, 0, sizeof(f));
    memset(input, 0, sizeof(input));
}

static void change_other(struct ui *ui, const struct person *p) {
    struct field f[2] = { { "New password", true, "" }, { "New password again", true, "" } };
    char input[2 * UI_TEXT_MAX + 3], said[300], title[80], why[160], command[64];
    snprintf(title, sizeof(title), "A new password for %s", p->name);
    snprintf(why, sizeof(why), "This changes the password of %s.", p->name);
    snprintf(command, sizeof(command), "/bin/passwd %s", p->name);
    if (!account_valid_name(p->name) || !ask(ui, title, "Change", "", f, 2, wrong_new)) return;
    snprintf(input, sizeof(input), "%s\n%s\n", f[0].text, f[1].text);
    enum admin_result result = admin_run_with(ui, why, command, input, said, sizeof(said));
    memset(f, 0, sizeof(f));
    memset(input, 0, sizeof(input));
    if (result == ADMIN_FAILED) dialog_message(ui, "Not changed", last_words(said));
    if (result == ADMIN_DONE) notify("Accounts", "The password is changed.", "person");
}

/* ---- Adding and removing ------------------------------------------------------------------- */

static const char *wrong_person(const struct field *f, int *which) {
    *which = 0;
    if (strlen(f[0].text) > FULL_MAX) return "That full name is too long.";
    for (const char *p = f[0].text; *p; p++) if (*p == ':' || iscntrl((unsigned char)*p)) return "A full name cannot have a ':' in it.";
    *which = 1;
    if (!account_valid_name(f[1].text)) return "A user name has small letters, digits, - and _, and begins with a letter.";
    if (getpwnam(f[1].text)) return "Somebody has that user name already.";
    return wrong_password(f, 2, which);
}

/* As one word for /bin/sh, whatever is in it. */
static void quote(char *out, size_t size, const char *text) {
    size_t n = 0;
    out[n++] = '\'';
    for (; *text && n + 6 < size; text++) {
        if (*text == '\'') {
            memcpy(out + n, "'\\''", 4);
            n += 4;
        } else {
            out[n++] = *text;
        }
    }
    out[n++] = '\'';
    out[n] = '\0';
}

static void add_person(struct ui *ui) {
    struct field f[4] = { { "Full name", false, "" }, { "User name", false, "" }, { "Password", true, "" }, { "Password again", true, "" } };
    char input[2 * UI_TEXT_MAX + 3], said[300], full[4 * FULL_MAX + 8], command[sizeof(full) + 120];
    if (!ask(ui, "Add a person", "Add", "The user name is what they type to log in.", f, 4, wrong_person)) return;
    quote(full, sizeof(full), f[0].text[0] ? f[0].text : f[1].text);
    snprintf(command, sizeof(command), "/bin/adduser %s %s && /bin/passwd %s", f[1].text, full, f[1].text);
    snprintf(input, sizeof(input), "%s\n%s\n", f[2].text, f[3].text);
    enum admin_result result = admin_run_with(ui, "This adds somebody who can use this machine.", command, input, said, sizeof(said));
    memset(f, 0, sizeof(f));
    memset(input, 0, sizeof(input));
    if (result == ADMIN_FAILED) dialog_message(ui, "Not added", last_words(said));
}

static void remove_person(struct ui *ui, const struct person *p) {
    static const char *const answers[] = { "Delete their files", "Keep their files", "Cancel" };
    char text[300], said[300], command[64];
    snprintf(text, sizeof(text), "Remove %s? They cannot log in any more. Files that are kept go to /home/%s.old, which only root can open.",
             p->name, p->name);
    int answer = dialog_ask(ui, "Remove a person", text, answers, 3);
    if (answer < 0 || answer > 1 || !account_valid_name(p->name)) return;
    snprintf(command, sizeof(command), "/bin/deluser %s%s", answer == 0 ? "-r " : "", p->name);
    snprintf(text, sizeof(text), answer == 0 ? "This removes %s and deletes their files for ever." : "This removes %s.", p->name);
    if (admin_run_with(ui, text, command, NULL, said, sizeof(said)) == ADMIN_FAILED) dialog_message(ui, "Not removed", last_words(said));
}

/* ---- The page ---------------------------------------------------------------------------------- */

static void add(void) {
    struct ui_widget *const all[] = { &own_card, &own, &more_card, &more, &list_title, &list, &password, &less };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
}

static void show(void) {
    page_card(&own_card, &own, 90, 28);
    page_card(&more_card, &more, 90, 28);
    page_wide(&list_title, 26, 0);
    page_wide(&list, 0, 44);
    page_buttons((struct ui_widget *const[]){ &password, &less }, (const int[]){ 160, 100 }, 2);
    look();
}

static const struct person *myself(void) {
    for (int i = 0; i < list.count; i++) if (people[i].id == getuid()) return &people[i];
    return NULL;
}

static void change(const struct person *p) {
    if (p == NULL) return;
    if (p->id == getuid() && p->id != 0) change_own(&ui);
    else change_other(&ui, p);
}

static void act(const struct ui_action *a) {
    const struct person *p = chosen();
    if (a->kind == UI_SELECTED && a->widget == &list) {
        show_chosen();
        ui_draw(&ui);
    }
    if (a->kind != UI_CLICKED) return;
    if (a->widget == &own) change(myself());
    if (a->widget == &password) change(p);
    if (a->widget == &more) add_person(&ui);
    if (a->widget == &less && p) remove_person(&ui, p);
    page_again();
}

const struct page accounts_page = { add, show, act, NULL };
