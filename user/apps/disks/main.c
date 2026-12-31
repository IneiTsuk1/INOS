/* Disks: every disk and partition, how full it is and where it is mounted.
   Here they are opened, mounted, and unmounted before a stick is pulled out. Encrypted
   ones are unlocked, and other systems' disks, which INOS leaves as they are, can be
   opened for changes. */
#include "disks.h"
#include "admin.h"
#include "canvas.h"
#include "dialog.h"
#include "font.h"
#include "theme.h"
#include "ui.h"

#define PAD      12
#define CARD_H   132
#define BUTTON_H 30
#define LOOK_MS  2000
#define CTRL(c)  ((c) & 0x1F)

enum { OPEN = 1, CHANGE, ALLOW };

static struct ui ui;
static void draw_card(struct canvas *c, const struct ui_widget *w);
static struct ui_widget list = UI_ICONS_INIT(UI_VIEW_ROWS), card = UI_DRAWING_INIT(draw_card);
static struct ui_widget open_it = UI_BUTTON_INIT("Open"), change = UI_BUTTON_INIT("Mount"), allow = UI_BUTTON_INIT("Allow changes"), status = UI_LABEL_INIT("");
static struct ui_menu menu = { .title = "", .items = { "Open", "Mount", "Allow changes" }, .ids = { OPEN, CHANGE, ALLOW }, .count = 2 };

static struct volume volumes[MOST_VOLUMES];
static const char *names[MOST_VOLUMES], *icons[MOST_VOLUMES], *notes[MOST_VOLUMES];
static char name_text[MOST_VOLUMES][56], note_text[MOST_VOLUMES][96], said[200];

static void size_words(char *out, size_t size, uint64_t bytes) {
    double mb = (double)bytes / (1024 * 1024);
    if (mb < 0.95) snprintf(out, size, "%lu KB", (unsigned long)(bytes / 1024));
    else if (mb < 100) snprintf(out, size, "%.1f MB", mb);
    else if (mb < 1000) snprintf(out, size, "%.0f MB", mb);
    else snprintf(out, size, "%.1f GB", mb / 1024);
}

static const struct volume *chosen(void) {
    return list.selected >= 0 && list.selected < list.count ? &volumes[list.selected] : NULL;
}

static bool is_encrypted(const struct volume *v) { return strcmp(v->holds, "luks") == 0; }

/* What is in this encrypted disk, if it is unlocked. */
static const struct volume *unlocked(const struct volume *v) {
    for (int i = 0; i < list.count; i++) if (strcmp(volumes[i].under, v->name) == 0) return &volumes[i];
    return NULL;
}

/* INOS itself runs from this one. */
static bool is_system(const struct volume *v) {
    return v->mounted && strcmp(v->path, "/") == 0;
}

/* ---- What is shown ---------------------------------------------------------------------- */

static void draw_card(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    const struct volume *v = chosen();
    int size = th->text_size, line = font_height(size) + 4, x = 14, wide = c->width - 2 * x, y = 12;
    char text[200], title[48], used[24], room[24];
    (void)w;
    canvas_round(c, 0, 0, c->width, c->height, 8, th->button, 255);
    canvas_round(c, 1, 1, c->width - 2, c->height - 2, 7, th->field, 255);
    if (v == NULL) {
        font_draw_in(c, x, y, wide, "Choose a disk to see more about it.", th->dim, size);
        return;
    }
    volume_title(v, title, sizeof(title));
    size_words(room, sizeof(room), (uint64_t)v->kb * 1024);
    snprintf(text, sizeof(text), "%s, %s", title, room);
    font_draw_in(c, x, y, wide, text, th->ink, size + 2);
    y += font_height(size + 2) + 8;

    canvas_round(c, x, y, wide, 10, 5, th->pressed, 255);
    if (v->counted) {
        int filled = (int)((double)wide * (double)v->used / (double)v->room);
        if (filled < 10) filled = 10;
        canvas_round(c, x, y, filled, 10, 5, v->used > v->room / 10 * 9 ? th->alert : th->accent, 255);
        size_words(used, sizeof(used), v->used);
        size_words(room, sizeof(room), v->room);
        snprintf(text, sizeof(text), "%s of %s used", used, room);
    } else if (v->parts) {
        snprintf(text, sizeof(text), "It has %d part%s, which are in the list too", v->parts, v->parts == 1 ? "" : "s");
    } else if (is_encrypted(v)) {
        const struct volume *in = unlocked(v);
        if (in) snprintf(text, sizeof(text), "Encrypted, and unlocked: see %s in the list", in->name);
        else snprintf(text, sizeof(text), "Encrypted. Unlock it to use what is on it");
    } else {
        snprintf(text, sizeof(text), v->mounted ? "How full it is, is not known" : "Mount it to use what is on it");
    }
    y += 16;
    font_draw_in(c, x, y, wide, text, th->ink, size);
    y += line;

    if (v->mounted) {
        const char *more = is_system(v) ? ". INOS runs from it" : v->can_change ? ", to be read: it is not INOS's own" :
                           v->read_only ? ", can only be read" : "";
        snprintf(text, sizeof(text), "%s at %s%s", v->type, v->path, more);
    }
    else snprintf(text, sizeof(text), "%s", v->parts ? "" : v->read_only ? "Not mounted, can only be read" : "Not mounted");
    font_draw_in(c, x, y, wide, text, th->dim, size);
    y += line;

    if (v->failed) snprintf(text, sizeof(text), "%lu transfer%s failed: copy what matters from it soon", v->failed, v->failed == 1 ? "" : "s");
    else if (strcmp(v->model, "-") != 0) snprintf(text, sizeof(text), "%s (%s)", v->model, v->name);
    else snprintf(text, sizeof(text), "Its name is %s", v->name);
    font_draw_in(c, x, y, wide, text, v->failed ? th->alert : th->dim, size);
}

/* What can be done with the chosen one. */
static void set_buttons(void) {
    const struct volume *v = chosen();
    open_it.disabled = !v || !v->mounted;
    change.label = menu.items[1] = v && v->under[0] ? "Lock" : v && v->mounted ? "Unmount" : v && is_encrypted(v) ? "Unlock" : "Mount";
    change.disabled = !v || v->parts || is_system(v) || (is_encrypted(v) && unlocked(v));
    allow.hidden = !v || !v->can_change;
    menu.count = allow.hidden ? 2 : 3;
    status.label = said;
}

static void refresh(void) {
    static struct volume before[MOST_VOLUMES];
    const struct volume *was = chosen();
    char name[VOLUME_NAME] = "";
    if (was) snprintf(name, sizeof(name), "%s", was->name);
    memcpy(before, volumes, sizeof(before));
    memset(volumes, 0, sizeof(volumes));
    int count = volumes_look(volumes, MOST_VOLUMES), line = -1;
    if (count < 0) {
        count = 0;
        snprintf(said, sizeof(said), "The disks cannot be read.");
    }
    for (int i = 0; i < count; i++) {
        const struct volume *v = &volumes[i];
        char title[48], size[24];
        volume_title(v, title, sizeof(title));
        size_words(size, sizeof(size), (uint64_t)v->kb * 1024);
        snprintf(name_text[i], sizeof(name_text[i]), "%s%s", v->whole[0] ? "    " : "", title);
        if (v->mounted) snprintf(note_text[i], sizeof(note_text[i]), "%s\t%s", size, v->path);
        else snprintf(note_text[i], sizeof(note_text[i]), "%s\t%s", size, v->parts ? "" : is_encrypted(v) ? "Encrypted" : "Not mounted");
        names[i] = name_text[i];
        icons[i] = "place-disk";
        notes[i] = note_text[i];
        if (strcmp(v->name, name) == 0) line = i;
        else if (line < 0 && name[0] == '\0' && is_system(v)) line = i;
    }
    list.items = names;
    list.icons = icons;
    list.notes = notes;
    list.count = count;
    list.selected = line;
    set_buttons();
    if (ui.count > 0 && memcmp(before, volumes, sizeof(before)) != 0) ui_draw(&ui);
}

/* ---- What can be done -------------------------------------------------------------------- */

static void open_chosen(void) {
    const struct volume *v = chosen();
    if (v == NULL || !v->mounted) return;
    char path[sizeof(v->path)];
    snprintf(path, sizeof(path), "%s", v->path);
    pid_t pid = fork();
    if (pid == 0) {
        execl("/bin/app", "app", "run", "filemanager", path, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) dialog_message(&ui, "Not opened", strerror(errno));
}

/* Unlock an encrypted disk, or lock it again. */
static void unlock(const struct volume *v, const char *title, bool open) {
    char command[80], why[200], answer[300] = "", passphrase[UI_TEXT_MAX + 1] = "";
    if (open) {
        snprintf(why, sizeof(why), "\"%s\" (%s) is encrypted. Type its passphrase.", title, v->name);
        if (!dialog_password(&ui, "Unlock", why, passphrase, UI_TEXT_MAX)) return;
        strcat(passphrase, "\n");
    }
    snprintf(command, sizeof(command), "/bin/cryptdisk %s %s", open ? "open" : "close", v->name);
    snprintf(why, sizeof(why), "%s \"%s\" (%s).", open ? "Unlock" : "Lock", title, v->name);
    enum admin_result result = admin_run_with(&ui, why, command, open ? passphrase : NULL, answer, sizeof(answer));
    memset(passphrase, 0, sizeof(passphrase));
    if (result == ADMIN_FAILED) dialog_message(&ui, open ? "Not unlocked" : "Not locked", answer[0] ? answer : "It did not work.");
    if (result == ADMIN_DONE) snprintf(said, sizeof(said), open ? "It is unlocked." : "It is locked.");
}

/* Mount another system's disk again, now for changes. */
static void allow_changes(void) {
    const struct volume *now = chosen();
    char command[200], why[200], text[300], answer[300], title[48], place[64];
    if (now == NULL || allow.hidden) return;
    struct volume v = *now;
    volume_title(&v, title, sizeof(title));
    volume_place(&v, place, sizeof(place));
    if (strcmp(place, v.path) != 0) return;
    snprintf(text, sizeof(text), "\"%s\" (%s) is not marked as INOS's own: another system may need what is on it. Until it is unmounted, INOS may then change it.",
             title, v.name);
    if (!dialog_confirm(&ui, "Allow changes", text, "Allow changes")) return;
    snprintf(command, sizeof(command), "/bin/umount %s && /bin/mount -w %s %s", place, v.name, place);
    snprintf(why, sizeof(why), "Allow changes on \"%s\" (%s).", title, v.name);
    enum admin_result result = admin_run(&ui, why, command, answer, sizeof(answer));
    if (result == ADMIN_FAILED) dialog_message(&ui, "Not changed", answer[0] ? answer : "It did not work.");
    if (result == ADMIN_DONE) snprintf(said, sizeof(said), "What is on it can be changed now.");
}

static void change_chosen(void) {
    const struct volume *now = chosen();
    char command[160], why[200], answer[300], title[48], place[64];
    if (now == NULL || change.disabled) return;
    struct volume v = *now;                     /* the list goes on while we ask */
    volume_title(&v, title, sizeof(title));
    if (v.under[0] || is_encrypted(&v)) {
        unlock(&v, title, !v.under[0]);
        return;
    }
    volume_place(&v, place, sizeof(place));
    if (v.mounted) {
        /* `place` is where it is now, unless that has other characters in it. */
        if (strcmp(place, v.path) != 0) {
            dialog_message(&ui, "Not unmounted", "It is mounted at a place with special characters in its name. Use umount in a terminal.");
            return;
        }
        snprintf(command, sizeof(command), "/bin/umount %s", place);
        snprintf(why, sizeof(why), "Unmount \"%s\" (%s).", title, v.name);
    } else {
        snprintf(command, sizeof(command), "/bin/mount %s %s", v.name, place);
        snprintf(why, sizeof(why), "Mount \"%s\" (%s) at %s.", title, v.name, place);
    }
    enum admin_result result = admin_run(&ui, why, command, answer, sizeof(answer));
    if (result == ADMIN_FAILED) dialog_message(&ui, v.mounted ? "Not unmounted" : "Not mounted", answer[0] ? answer : "It did not work.");
    if (result == ADMIN_DONE && v.mounted) snprintf(said, sizeof(said), "Everything is on it. It can be taken out now.");
    else if (result == ADMIN_DONE) snprintf(said, sizeof(said), "Mounted at %s.", place);
}

/* ---- The window ---------------------------------------------------------------------------- */

static void place_all(void) {
    int buttons = ui.height - PAD - BUTTON_H, card_y = buttons - PAD - CARD_H;
    ui_place(&list, PAD, PAD, ui.width - 2 * PAD, card_y - 2 * PAD);
    ui_place(&card, PAD, card_y, ui.width - 2 * PAD, CARD_H);
    ui_place(&status, PAD + 2, buttons + 5, ui.width - 2 * PAD - 324, 22);
    ui_place(&allow, ui.width - PAD - 310, buttons, 116, BUTTON_H);
    ui_place(&open_it, ui.width - PAD - 186, buttons, 88, BUTTON_H);
    ui_place(&change, ui.width - PAD - 90, buttons, 90, BUTTON_H);
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(void) {
    if (ui_open(&ui, "Disks", 580, 480, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "disks: no desktop\n");
        return 1;
    }
    refresh();
    struct ui_widget *all[] = { &list, &allow, &open_it, &change, &card, &status };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    place_all();
    ui_draw(&ui);
    int64_t next = now_ms() + LOOK_MS;
    for (;;) {
        int64_t left = next - now_ms();
        struct ui_action a = ui_wait(&ui, left > 0 ? (uint64_t)left : 0);
        if (a.kind == UI_CLOSED || (a.kind == UI_KEY && a.key == CTRL('Q'))) break;
        if (a.kind == UI_RESIZED) {
            place_all();
            ui_draw(&ui);
        }
        if (a.kind == UI_SELECTED) {
            said[0] = '\0';
            set_buttons();
            ui_draw(&ui);
        }
        if (a.kind == UI_OPENED || (a.kind == UI_CLICKED && a.widget == &open_it) || (a.kind == UI_MENU && a.id == OPEN)) open_chosen();
        else if ((a.kind == UI_CLICKED && a.widget == &change) || (a.kind == UI_MENU && a.id == CHANGE)) change_chosen();
        else if ((a.kind == UI_CLICKED && a.widget == &allow) || (a.kind == UI_MENU && a.id == ALLOW)) allow_changes();
        else if (a.kind == UI_CONTEXT && a.widget == &list && a.id >= 0) {
            refresh();
            ui_draw(&ui);
            if (!chosen()->parts && !is_system(chosen())) ui_popup(&ui, &menu);
            continue;
        } else if (now_ms() < next) continue;
        while (waitpid(-1, NULL, WNOHANG) > 0) { }      /* Files, when it has closed */
        next = now_ms() + LOOK_MS;
        if (ui.held >= 0 || ui.popup) continue;
        refresh();
        if (a.kind != UI_NOTHING) ui_draw(&ui);
    }
    ui_close(&ui);
    return 0;
}
