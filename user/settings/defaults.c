/* Settings, Default apps: for each kind of file, the app that opens it (lib/apps.h). */
#include "pages.h"
#include "apps.h"

#define MOST_KINDS 64
#define MOST_APPS  24

static struct ui_widget list = UI_ICONS_INIT(UI_VIEW_ROWS), with = UI_CARD_INIT("file", "", "opens with");
static struct ui_widget choice = UI_CHOICE_INIT(NULL, 0);

static struct app_info *apps;
static int app_count;
static char kinds[MOST_KINDS][APP_KIND_MAX];
static struct app_info now[MOST_KINDS];         /* what opens it */
static bool chosen[MOST_KINDS];                 /* because the user said so */
static const char *lines[MOST_KINDS], *icons[MOST_KINDS], *notes[MOST_KINDS];
static const char *offers[MOST_APPS + 1];       /* the first is no choice */
static char offer_names[MOST_APPS + 1][APP_NAME_MAX], offer_titles[MOST_APPS + 1][24], automatic[48];

static const char *kind_words(const char *kind) {
    return strcmp(kind, "folder") == 0 ? "Folders" : strcmp(kind, "text") == 0 ? "Other text" : kind;
}

/* What opens it if nobody chose: the first app by title. */
static const struct app_info *usual(const char *kind) {
    for (int i = 0; i < app_count; i++) if (apps_names_kind(&apps[i], kind)) return &apps[i];
    return NULL;
}

/* The drop-down, for the chosen kind. */
static void fill_choice(void) {
    int i = list.selected;
    choice.items = offers;
    choice.count = 0;
    choice.disabled = i < 0;
    with.label = i < 0 ? "Choose a kind of file" : lines[i];
    with.note = i < 0 ? "" : "When you double-click one, it opens with";
    if (i < 0) return;
    const struct app_info *first = usual(kinds[i]);
    snprintf(automatic, sizeof(automatic), "Automatic (%s)", first ? first->title : "none");
    offers[choice.count++] = automatic;
    choice.selected = 0;
    for (int a = 0; a < app_count && choice.count <= MOST_APPS; a++) {
        bool is_it = chosen[i] && strcmp(apps[a].name, now[i].name) == 0;
        /* Text can also be chosen for an ending that it does not name: Files offers that. */
        if (!is_it && !apps_names_kind(&apps[a], kinds[i])) continue;
        if (is_it) choice.selected = choice.count;
        snprintf(offer_names[choice.count], sizeof(offer_names[0]), "%s", apps[a].name);
        snprintf(offer_titles[choice.count], sizeof(offer_titles[0]), "%s", apps[a].title);
        offers[choice.count] = offer_titles[choice.count];
        choice.count++;
    }
}

static void look(void) {
    int was = list.selected, top = list.top;
    free(apps);
    apps = apps_installed(&app_count);
    int count = apps_kinds(apps, app_count, kinds, MOST_KINDS);
    for (int i = 0; i < count; i++) {
        chosen[i] = apps_chosen(kinds[i], &now[i]);
        const struct app_info *first = usual(kinds[i]);
        if (!chosen[i] && first) now[i] = *first;
        lines[i] = kind_words(kinds[i]);
        icons[i] = now[i].name;
        notes[i] = now[i].title;
    }
    ui_icons_set(&list, lines, icons, notes, NULL, count);
    list.top = top < count ? top : 0;
    ui_choose(&list, was < 0 && count > 0 ? 0 : was);
    fill_choice();
}

static void add(void) {
    ui_add(&ui, &with);
    ui_add(&ui, &choice);
    ui_add(&ui, &list);
}

static void show(void) {
    page_card(&with, &choice, 200, 28);
    page_wide(&list, 0, 0);
    look();
}

static void act(const struct ui_action *a) {
    if (a->kind != UI_SELECTED) return;
    if (a->widget == &list) {
        fill_choice();
        ui_draw(&ui);
    }
    if (a->widget != &choice || list.selected < 0 || choice.selected < 0) return;
    if (apps_choose(kinds[list.selected], choice.selected == 0 ? NULL : offer_names[choice.selected]) < 0) {
        notify("Settings", strerror(errno), "settings");
    }
    page_again();
}

const struct page defaults_page = { add, show, act, NULL };
