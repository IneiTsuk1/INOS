/* settings: how the desktop looks and behaves, which app opens what, the people who
   use this machine, and what it is. What is changed here is saved in the user's home
   directory (lib/settings.h), and every program shows it at once.

   This file has the window: at the left who is logged in, a search and the sections,
   and at the right the title of a page. The pages are in files of their own (pages.h). */
#include "pages.h"
#include "settings.h"

#define W        860
#define H        580
#define PAD      12
#define SIDE_W   220
#define LEFT     (SIDE_W + 2 * PAD)     /* where the pages begin */
#define WIDEST   900                    /* a page */
#define TITLE_Y  14
#define TITLE_H  32
#define TOP      60                     /* the first card */
#define CARD_H   62
#define GAP      6
#define MOST_FOUND 7
#define REFRESH_MS 10000                /* the network and the disks change by themselves */

struct ui ui;

static const struct { const char *title, *icon; enum page_id section; const struct page *page; } pages[PAGES] = {
    [PAGE_SYSTEM]     = { "System", "set-system", PAGE_SYSTEM, &system_page },
    [PAGE_NETWORK]    = { "Network & internet", "networkcheck", PAGE_NETWORK, &network_page },
    [PAGE_LOOK]       = { "Personalisation", "set-look", PAGE_LOOK, &look_page },
    [PAGE_APPS]       = { "Apps", "apps", PAGE_APPS, &apps_page },
    [PAGE_ACCOUNTS]   = { "Accounts", "person", PAGE_ACCOUNTS, &accounts_page },
    [PAGE_ACCESS]     = { "Accessibility", "set-access", PAGE_ACCESS, &access_page },
    [PAGE_SOUND]      = { "Sound", "set-sound", PAGE_SYSTEM, &sound_page },
    [PAGE_NOTICES]    = { "Notifications", "set-bell", PAGE_SYSTEM, &notices_page },
    [PAGE_STORAGE]    = { "Storage", "disks", PAGE_SYSTEM, &storage_page },
    [PAGE_ABOUT]      = { "About", "inos", PAGE_SYSTEM, &about_page },
    [PAGE_COLOURS]    = { "Colours", "set-colours", PAGE_LOOK, &colours_page },
    [PAGE_BACKGROUND] = { "Background", "picture", PAGE_LOOK, &background_page },
    [PAGE_DEFAULTS]   = { "Default apps", "file", PAGE_APPS, &defaults_page },
};

/* What the search finds. The words are what people may call it. */
static const struct { const char *title, *words; enum page_id page; } index[] = {
    { "Volume", "sound loud quiet speaker audio mute", PAGE_SOUND },
    { "Notifications", "quiet do not disturb pop up messages alerts", PAGE_NOTICES },
    { "Disks and storage", "disk space full usb stick mount storage drive", PAGE_STORAGE },
    { "About this machine", "processor memory version system information inos", PAGE_ABOUT },
    { "Network", "internet address router cable ethernet connection dns ip", PAGE_NETWORK },
    { "Light or dark", "theme mode colour colours night", PAGE_COLOURS },
    { "Accent colour", "theme blue violet mint coral amber color", PAGE_COLOURS },
    { "Background picture", "wallpaper desktop image", PAGE_BACKGROUND },
    { "Icons on the desktop", "wallpaper files show hide", PAGE_LOOK },
    { "Installed apps", "applications programs install remove uninstall update", PAGE_APPS },
    { "Default apps", "open with file types extension", PAGE_DEFAULTS },
    { "Your password", "account change security login", PAGE_ACCOUNTS },
    { "Add or remove people", "person user users account accounts family other", PAGE_ACCOUNTS },
    { "Text size", "font larger bigger smaller letters", PAGE_ACCESS },
    { "Animations", "motion fade effects movement", PAGE_ACCESS },
};
#define INDEX ((int)(sizeof(index) / sizeof(index[0])))

static enum page_id page;
static struct ui_widget you = UI_CARD_OPENS_INIT("person", "", ""), search = { .kind = UI_TEXTBOX, .label = "Find a setting" }, sections = UI_ICONS_INIT(UI_VIEW_SIDE);
static struct ui_widget back = UI_ICON_BUTTON_INIT("back", "Back"), heading = UI_LABEL_INIT("");
static struct ui_widget found[MOST_FOUND], nothing = UI_LABEL_INIT("No setting is called that.");
static int found_index[MOST_FOUND], found_count;
static const char *section_names[SECTIONS], *section_icons[SECTIONS];
static char full_name[64], user_name[40];

/* ---- Placing (pages.h) ------------------------------------------------------------------ */

static int next_y;
static struct ui_widget *last_card;
static int card_x;                      /* what is on it begins here */

static int page_width(void) {
    int w = ui.width - LEFT - 20;
    return w > WIDEST ? WIDEST : w;
}

void page_card(struct ui_widget *card, struct ui_widget *control, int w, int h) {
    ui_place(card, LEFT, next_y, page_width(), CARD_H);
    card->hidden = false;
    card->max = 0;
    last_card = card;
    card_x = LEFT + page_width() - 14;
    next_y += CARD_H + GAP;
    if (control) page_control(control, w, h);
}

void page_control(struct ui_widget *control, int w, int h) {
    card_x -= w;
    ui_place(control, card_x, last_card->y + (CARD_H - h) / 2, w, h);
    control->hidden = false;
    card_x -= 10;
    last_card->max = last_card->x + last_card->w - card_x;
}

void page_wide(struct ui_widget *w, int h, int below) {
    if (h == 0) h = ui.height - PAD - below - next_y;
    ui_place(w, LEFT, next_y, page_width(), h > 40 || below == 0 ? h : 40);
    w->hidden = false;
    next_y += w->h + GAP;
}

void page_add(struct ui_widget *const *all, size_t count) {
    for (size_t i = 0; i < count; i++) ui_add(&ui, all[i]);
}

void page_buttons(struct ui_widget *const *buttons, const int *widths, int count) {
    int x = LEFT + page_width();
    for (int i = count - 1; i >= 0; i--) {
        x -= widths[i];
        ui_place(buttons[i], x, next_y + 4, widths[i], 28);
        buttons[i]->hidden = false;
        x -= 8;
    }
    next_y += 32 + GAP;
}

/* ---- The window -------------------------------------------------------------------------- */

static void place_side(void) {
    ui_place(&you, PAD, PAD, SIDE_W - PAD, 60);
    ui_place(&search, PAD, 84, SIDE_W - PAD, 30);
    ui_place(&sections, PAD - 4, 124, SIDE_W - PAD + 8, ui.height - 124 - PAD);
}

static bool searching(void) {
    return ui_text(&search)[0] != '\0';
}

/* Everything at the right is hidden, and then the page shows what is its own. */
static void clear(void) {
    for (int i = 0; i < ui.count; i++) ui.widgets[i]->hidden = true;
    you.hidden = search.hidden = sections.hidden = heading.hidden = false;
    next_y = TOP;
}

/* Is every word of what is typed the beginning of a word of this one? */
static bool matches(int i, const char *typed) {
    char all[200], word[64];
    snprintf(all, sizeof(all), " %s %s %s", index[i].title, pages[index[i].page].title, index[i].words);
    for (const char *p = typed; ; ) {
        p += strspn(p, " ");
        size_t n = strcspn(p, " ");
        if (n == 0) return true;
        snprintf(word, sizeof(word), " %.*s", (int)n, p);
        if (strcasestr(all, word) == NULL) return false;
        p += n;
    }
}

static void show_found(void) {
    clear();
    back.hidden = true;
    heading.label = "Search results";
    ui_place(&heading, LEFT, TITLE_Y, page_width(), TITLE_H);
    sections.selected = -1;
    found_count = 0;
    for (int i = 0; i < INDEX && found_count < MOST_FOUND; i++) {
        if (!matches(i, ui_text(&search))) continue;
        struct ui_widget *w = &found[found_count];
        w->icon = pages[index[i].page].icon;
        w->label = index[i].title;
        w->note = pages[index[i].page].title;
        found_index[found_count++] = i;
        page_card(w, NULL, 0, 0);
    }
    if (found_count == 0) page_wide(&nothing, 24, 0);
}

static void show(void) {
    if (searching()) {
        show_found();
    } else {
        bool inner = page >= SECTIONS;
        clear();
        back.hidden = !inner;
        ui_place(&back, LEFT - 4, TITLE_Y + 2, 28, 28);
        ui_place(&heading, LEFT + (inner ? 32 : 0), TITLE_Y, page_width() - 32, TITLE_H);
        heading.label = pages[page].title;
        ui_choose(&sections, (int)pages[page].section);
        pages[page].page->show();
    }
    if (ui.focus >= 0 && ui.widgets[ui.focus]->hidden) ui_focus(&ui, &sections);
    ui_draw(&ui);
}

static void leave(void) {
    if (pages[page].page->leave) pages[page].page->leave();
}

void page_open(enum page_id now) {
    leave();
    ui_text_set(&search, "");
    page = now;
    show();
}

void page_again(void) {
    show();
}

static int wait_ms = REFRESH_MS;

void page_soon(int ms) {
    wait_ms = ms;
}

void page_save(const char *file, const char *name, const char *value) {
    if (setting_set(file, name, value) == 0 && settings_changed() == 0) return;
    notify("Settings", strerror(errno), "settings");
}

void page_start(const char *app) {
    char arguments[40];
    snprintf(arguments, sizeof(arguments), "run %s", app);
    struct spawn_request r = { "/bin/app", arguments, { -1, -1, -1 }, 0 };
    if (spawn(&r) < 0) notify("Settings", strerror(errno), "settings");
}

static void find_you(void) {
    const struct passwd *pw = getpwuid(getuid());
    snprintf(user_name, sizeof(user_name), "%s", pw ? pw->pw_name : "");
    snprintf(full_name, sizeof(full_name), "%s", pw && pw->pw_gecos[0] ? pw->pw_gecos : user_name);
    you.label = full_name;
    you.note = user_name;
}

static void add_widgets(void) {
    ui_add(&ui, &you);
    ui_add(&ui, &search);
    ui_add(&ui, &sections);
    ui_add(&ui, &back);
    ui_add(&ui, &heading);
    heading.size = 20;
    for (int i = 0; i < MOST_FOUND; i++) {
        found[i] = (struct ui_widget)UI_CARD_OPENS_INIT(NULL, NULL, NULL);
        ui_add(&ui, &found[i]);
    }
    ui_add(&ui, &nothing);
    for (int i = 0; i < PAGES; i++) pages[i].page->add();
    for (int i = 0; i < SECTIONS; i++) {
        section_names[i] = pages[i].title;
        section_icons[i] = pages[i].icon;
    }
    ui_icons_set(&sections, section_names, section_icons, NULL, NULL, SECTIONS);
}

/* The page with this name, also by the names that they had. */
static enum page_id page_called(const char *name) {
    if (strcasecmp(name, "appearance") == 0) return PAGE_COLOURS;
    if (strcasecmp(name, "wallpaper") == 0) return PAGE_BACKGROUND;
    for (int i = 0; i < PAGES; i++) if (strcasecmp(name, pages[i].title) == 0) return (enum page_id)i;
    return PAGE_SYSTEM;
}

/* settings [PAGE] */
int main(int argc, char **argv) {
    if (ui_open(&ui, "Settings", W, H, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "settings: no desktop\n");
        return 1;
    }
    add_widgets();
    find_you();
    place_side();
    ui_focus(&ui, &sections);
    page_open(argc > 1 ? page_called(argv[1]) : PAGE_SYSTEM);
    for (;;) {
        struct ui_action a = ui_wait(&ui, (uint64_t)wait_ms);
        wait_ms = REFRESH_MS;
        while (waitpid(-1, NULL, WNOHANG) > 0) { }      /* the sounds, and apps from here */
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_RESIZED) place_side();
        if (a.kind == UI_THEME || a.kind == UI_RESIZED || (a.kind == UI_CHANGED && a.widget == &search)) {
            show();
        } else if (a.kind == UI_KEY && a.key == 27 && searching()) {
            page_open(page);
        } else if (a.kind == UI_ENTERED && a.widget == &search) {
            if (searching() && found_count > 0) page_open(index[found_index[0]].page);
        } else if (a.kind == UI_CLICKED && a.widget == &you) {
            page_open(PAGE_ACCOUNTS);
        } else if (a.kind == UI_CLICKED && a.widget == &back) {
            page_open(pages[page].section);
        } else if (a.kind == UI_KEY && a.key == '\b' && page >= SECTIONS && !searching()) {
            page_open(pages[page].section);
        } else if (a.kind == UI_CLICKED && a.widget >= found && a.widget < found + MOST_FOUND) {
            page_open(index[found_index[a.widget - found]].page);
        } else if ((a.kind == UI_SELECTED || a.kind == UI_OPENED) && a.widget == &sections) {
            if (a.id >= 0) page_open((enum page_id)a.id);
        } else if (!searching()) {
            pages[page].page->act(&a);
        }
    }
    leave();
    ui_close(&ui);
    return 0;
}
