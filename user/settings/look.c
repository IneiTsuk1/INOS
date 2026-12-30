/* Settings: Personalisation, with Colours and Background, and Accessibility. */
#include "pages.h"
#include "dirent.h"
#include "settings.h"
#include "theme.h"

#define PICTURES "/pictures/wallpapers"
#define MAX_PICTURES 30

static void add_all(struct ui_widget *const *all, size_t count) {
    for (size_t i = 0; i < count; i++) ui_add(&ui, all[i]);
}
#define ADD(...) do { struct ui_widget *const all[] = { __VA_ARGS__ }; add_all(all, sizeof(all) / sizeof(all[0])); } while (0)

/* ---- Personalisation --------------------------------------------------------------------- */

static struct ui_widget to_background = UI_CARD_OPENS_INIT("picture", "Background", "The picture behind the windows");
static struct ui_widget to_colours = UI_CARD_OPENS_INIT("set-colours", "Colours", "Light or dark, and the accent colour");
static struct ui_widget icons_card = UI_CARD_INIT("folder", "Icons on the desktop", "Show what is in the Desktop folder on the background");
static struct ui_widget icons = UI_SWITCH_INIT(0);

static void look_add(void) {
    ADD(&to_background, &to_colours, &icons_card, &icons);
}

static void look_show(void) {
    icons.value = setting_is_on(DESKTOP_FILE, "icons", true);
    page_card(&to_background, NULL, 0, 0);
    page_card(&to_colours, NULL, 0, 0);
    page_card(&icons_card, &icons, 40, 24);
}

static void look_act(const struct ui_action *a) {
    if (a->kind == UI_CLICKED && a->widget == &to_background) page_open(PAGE_BACKGROUND);
    if (a->kind == UI_CLICKED && a->widget == &to_colours) page_open(PAGE_COLOURS);
    if (a->kind == UI_CHANGED && a->widget == &icons) page_save(DESKTOP_FILE, "icons", icons.value ? "on" : "off");
}

const struct page look_page = { look_add, look_show, look_act, NULL };

/* ---- Colours ------------------------------------------------------------------------------ */

static const struct { const char *name; uint32_t colour; } accents[] = {
    { "Aurora blue", 0x478BDE }, { "Violet", 0x8876D9 }, { "Mint", 0x4FBF9F }, { "Coral", 0xEF7F74 }, { "Amber", 0xE5A33D },
};
#define ACCENTS ((int)(sizeof(accents) / sizeof(accents[0])))
static const char *const modes[] = { "Light", "Dark" };

static struct ui_widget mode_card = UI_CARD_INIT("set-colours", "Choose your mode", "For windows. The bar and the dock are dark in both");
static struct ui_widget mode = UI_CHOICE_INIT(modes, 2);
static struct ui_widget accent_card = UI_CARD_INIT("set-look", "Accent colour", ""), accent[ACCENTS];

static void colours_add(void) {
    ADD(&mode_card, &mode, &accent_card);
    for (int i = 0; i < ACCENTS; i++) {
        accent[i] = (struct ui_widget)UI_RADIO_INIT(accents[i].name, 1, 0);
        accent[i].colour = accents[i].colour;
        ui_add(&ui, &accent[i]);
    }
}

static void colours_show(void) {
    char value[16];
    mode.selected = setting_get(THEME_FILE, "base", value, sizeof(value)) && strcmp(value, "dark") == 0;
    accent_card.note = "One of your own";
    page_card(&mode_card, &mode, 120, 28);
    page_card(&accent_card, NULL, 0, 0);
    for (int i = ACCENTS - 1; i >= 0; i--) {
        accent[i].value = theme()->accent == accents[i].colour;
        if (accent[i].value) accent_card.note = accents[i].name;
        page_control(&accent[i], 28, 28);
    }
}

static void colours_act(const struct ui_action *a) {
    char text[8];
    if (a->kind == UI_SELECTED && a->widget == &mode) page_save(THEME_FILE, "base", mode.selected ? "dark" : "light");
    if (a->kind != UI_CHANGED || a->widget < accent || a->widget >= accent + ACCENTS) return;
    snprintf(text, sizeof(text), "#%06x", (unsigned)a->widget->colour);
    page_save(THEME_FILE, "accent", text);              /* EVENT_THEME comes: then it shows again */
}

const struct page colours_page = { colours_add, colours_show, colours_act, NULL };

/* ---- Background ------------------------------------------------------------------------------ */

static struct ui_widget pictures = UI_ICONS_INIT(UI_VIEW_ROWS), about_pictures = UI_LABEL_INIT("Pictures in " PICTURES " can be chosen here.");
static char picture_paths[MAX_PICTURES][128], picture_names[MAX_PICTURES][64];
static const char *picture_lines[MAX_PICTURES], *picture_icons[MAX_PICTURES];
static int picture_count;

static void add_picture(const char *path, const char *name) {
    if (picture_count == MAX_PICTURES) return;
    int i = picture_count++;
    snprintf(picture_paths[i], sizeof(picture_paths[i]), "%s", path);
    snprintf(picture_names[i], sizeof(picture_names[i]), "%s", name);
    picture_names[i][0] = (char)toupper((unsigned char)picture_names[i][0]);
    picture_lines[i] = picture_names[i];
    picture_icons[i] = i == 0 ? "clock" : "file-picture";
}

static void find_pictures(void) {
    picture_count = 0;
    add_picture("dynamic", "Changes with the time of day");
    DIR *d = opendir(PICTURES);
    for (struct dirent *e; d && (e = readdir(d)); ) {
        size_t n = strlen(e->d_name);
        char path[128], name[64];
        if (n < 5 || strcmp(e->d_name + n - 4, ".bmp") != 0 || n - 4 >= sizeof(name) ||
            snprintf(path, sizeof(path), PICTURES "/%s", e->d_name) >= (int)sizeof(path)) continue;
        snprintf(name, sizeof(name), "%.*s", (int)(n - 4), e->d_name);
        add_picture(path, name);
    }
    if (d) closedir(d);
}

static void background_add(void) {
    ADD(&about_pictures, &pictures);
}

static void background_show(void) {
    char value[128];
    int now = -1;                               /* a picture from somewhere else */
    find_pictures();
    setting_get(DESKTOP_FILE, "wallpaper", value, sizeof(value));
    for (int i = 0; i < picture_count; i++) if (strcmp(picture_paths[i], value[0] ? value : "dynamic") == 0) now = i;
    page_wide(&about_pictures, 24, 0);
    page_wide(&pictures, 0, 0);
    ui_icons_set(&pictures, picture_lines, picture_icons, NULL, NULL, picture_count);
    ui_choose(&pictures, now);
}

static void background_act(const struct ui_action *a) {
    if (a->kind == UI_SELECTED && a->widget == &pictures && a->id >= 0) page_save(DESKTOP_FILE, "wallpaper", picture_paths[a->id]);
}

const struct page background_page = { background_add, background_show, background_act, NULL };

/* ---- Accessibility ----------------------------------------------------------------------------- */

static struct ui_widget text_card = UI_CARD_INIT("set-text", "Text size", ""), text_size = UI_SLIDER_INIT(10, 15, 13);
static struct ui_widget motion_card = UI_CARD_INIT("set-motion", "Animations", "Windows and panels fade in and out");
static struct ui_widget motion = UI_SWITCH_INIT(0);
static char size_words[32];

static void access_add(void) {
    ADD(&text_card, &text_size, &motion_card, &motion);
}

static void access_show(void) {
    text_size.value = theme()->text_size;
    snprintf(size_words, sizeof(size_words), "%d pixels, in every window", text_size.value);
    text_card.note = size_words;
    motion.value = setting_is_on(DESKTOP_FILE, "animations", true);
    page_card(&text_card, &text_size, 200, 24);
    page_card(&motion_card, &motion, 40, 24);
}

static void access_act(const struct ui_action *a) {
    char text[8];
    if (a->kind != UI_CHANGED) return;
    if (a->widget == &motion) page_save(DESKTOP_FILE, "animations", motion.value ? "on" : "off");
    if (a->widget == &text_size && text_size.value != theme()->text_size) {
        snprintf(text, sizeof(text), "%d", text_size.value);
        page_save(THEME_FILE, "text_size", text);
    }
}

const struct page access_page = { access_add, access_show, access_act, NULL };
