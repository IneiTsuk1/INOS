/* settings: how the desktop looks and behaves, and what the machine is. What
   is changed here is saved in the user's home directory (lib/settings.h), and
   every program shows it at once. */
#include "libc.h"
#include "dirent.h"
#include "canvas.h"
#include "settings.h"
#include "theme.h"
#include "ui.h"

#define W       620
#define H       400
#define SIDE_W  150
#define X       (SIDE_W + 32)       /* where the pages begin */
#define PAGE_W  (W - X - 20)
#define PICTURES "/pictures/wallpapers"
#define MAX_PICTURES 30

enum page { APPEARANCE, WALLPAPER, SOUND, NOTIFICATIONS, ABOUT, PAGES };
static const char *const page_names[PAGES] = { "Appearance", "Wallpaper", "Sound", "Notifications", "About" };

static const struct { const char *label, *colour; } accents[] = {
    { "Aurora blue", "#478bde" }, { "Violet", "#8876d9" }, { "Mint", "#4fbf9f" }, { "Coral", "#ef7f74" },
    { "Amber", "#e5a33d" },
};
#define ACCENTS ((int)(sizeof(accents) / sizeof(accents[0])))
#define SWATCH 14

static struct ui ui;
static enum page page;
static struct ui_widget pages = UI_LIST_INIT, heading = UI_LABEL_INIT("");
/* Appearance */
static struct ui_widget light = UI_RADIO_INIT("Light", 1, 0), dark = UI_RADIO_INIT("Dark", 1, 0);
static struct ui_widget colours = UI_LABEL_INIT("Colours"), accent = UI_LABEL_INIT("Accent"), accent_radios[ACCENTS];
static struct ui_widget text_label = UI_LABEL_INIT("Text size"), text_size = UI_SLIDER_INIT(10, 15, 13);
static struct ui_widget text_sample = UI_LABEL_INIT("");
static struct ui_widget motion = UI_CHECKBOX_INIT("Windows and panels fade in and out", 0);
/* Wallpaper */
static struct ui_widget pictures = UI_LIST_INIT;
static struct ui_widget about_pictures = UI_LABEL_INIT("");
static struct ui_widget icons = UI_CHECKBOX_INIT("Show what is in the Desktop folder on it", 0);
/* Sound */
static struct ui_widget volume_label = UI_LABEL_INIT("Volume"), volume = UI_SLIDER_INIT(0, 100, 100);
static struct ui_widget volume_text = UI_LABEL_INIT(""), try_it = UI_BUTTON_INIT("Play a sound");
/* Notifications */
static struct ui_widget quiet = UI_CHECKBOX_INIT("Quiet: do not pop up, only keep them in quick settings", 0);
static struct ui_widget try_notice = UI_BUTTON_INIT("Send one");
/* About */
static struct ui_widget about = UI_LABEL_INIT("");

static char picture_paths[MAX_PICTURES][128], picture_names[MAX_PICTURES][64];
static const char *picture_lines[MAX_PICTURES];
static char size_words[16], volume_words[48], about_words[640];
static bool volume_unsaved;

static const struct { enum page page; struct ui_widget *widget; } on_pages[] = {
    { APPEARANCE, &colours }, { APPEARANCE, &light }, { APPEARANCE, &dark }, { APPEARANCE, &accent },
    { APPEARANCE, &accent_radios[0] }, { APPEARANCE, &accent_radios[1] }, { APPEARANCE, &accent_radios[2] },
    { APPEARANCE, &accent_radios[3] }, { APPEARANCE, &accent_radios[4] }, { APPEARANCE, &text_label },
    { APPEARANCE, &text_size }, { APPEARANCE, &text_sample }, { APPEARANCE, &motion },
    { WALLPAPER, &about_pictures }, { WALLPAPER, &pictures }, { WALLPAPER, &icons },
    { SOUND, &volume_label }, { SOUND, &volume }, { SOUND, &volume_text }, { SOUND, &try_it },
    { NOTIFICATIONS, &quiet }, { NOTIFICATIONS, &try_notice },
    { ABOUT, &about },
};
#define ON_PAGES (sizeof(on_pages) / sizeof(on_pages[0]))

/* ---- What is set now --------------------------------------------------------------------- */

static void add_picture(const char *path, const char *name) {
    if (pictures.count == MAX_PICTURES) return;
    int i = pictures.count++;
    snprintf(picture_paths[i], sizeof(picture_paths[i]), "%s", path);
    snprintf(picture_names[i], sizeof(picture_names[i]), "%s", name);
    picture_names[i][0] = (char)toupper((unsigned char)picture_names[i][0]);
    picture_lines[i] = picture_names[i];
}

static void find_pictures(void) {
    pictures.count = 0;
    pictures.items = picture_lines;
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

static void show_volume(void) {
    if (volume.disabled) snprintf(volume_words, sizeof(volume_words), "No sound card");
    else snprintf(volume_words, sizeof(volume_words), volume.value ? "%d%%" : "Silent", volume.value);
    volume_text.label = volume_words;
}

static void look(void) {
    char value[128];
    dark.value = setting_get(THEME_FILE, "base", value, sizeof(value)) && strcmp(value, "dark") == 0;
    light.value = !dark.value;
    for (int i = 0; i < ACCENTS; i++) accent_radios[i].value = theme()->accent == strtoul(accents[i].colour + 1, NULL, 16);
    text_size.value = theme()->text_size;
    snprintf(size_words, sizeof(size_words), "%d pixels", text_size.value);
    text_sample.label = size_words;
    motion.value = setting_is_on(DESKTOP_FILE, "animations", true);
    icons.value = setting_is_on(DESKTOP_FILE, "icons", true);
    quiet.value = setting_is_on(DESKTOP_FILE, "quiet", false);
    setting_get(DESKTOP_FILE, "wallpaper", value, sizeof(value));
    pictures.selected = value[0] ? -1 : 0;      /* -1: a picture from somewhere else */
    for (int i = 0; i < pictures.count; i++) if (strcmp(picture_paths[i], value) == 0) pictures.selected = i;
    int now = volume_get();
    volume.disabled = try_it.disabled = now < 0;
    if (!volume_unsaved) volume.value = now < 0 ? 0 : now;
    show_volume();
}

/* The value after `name` in a file of "name: value" lines. */
static void find_line(const char *path, const char *name, char *out, size_t size) {
    char line[256];
    FILE *f = fopen(path, "re");
    out[0] = '\0';
    while (f && out[0] == '\0' && fgets(line, sizeof(line), f)) {
        if (strncmp(line, name, strlen(name)) != 0) continue;
        const char *value = line + strlen(name);
        value += strspn(value, " \t:");
        snprintf(out, size, "%.*s", (int)strcspn(value, "\r\n"), value);
    }
    if (f) fclose(f);
}

static void describe_machine(void) {
    struct sysinfo s = { 0 };
    char address[32];
    sysinfo(&s);
    find_line("/proc/net", "Address", address, sizeof(address));
    long minutes = (long)s.uptime / 60;
    uint64_t unit = s.mem_unit ? s.mem_unit : 1;
    snprintf(about_words, sizeof(about_words),
             "INOS\n\nProcessors: %u\nMemory: %lu MiB, %lu MiB free\nNetwork: %s\nRunning for: %ld h %ld min\n"
             "Threads: %d",
             s.cpus, (unsigned long)(s.totalram * unit >> 20),
             (unsigned long)(s.freeram * unit >> 20), address[0] ? address : "not connected", minutes / 60, minutes % 60,
             (int)s.procs);
    about.label = about_words;
}

/* ---- Showing it ------------------------------------------------------------------------------ */

static void draw(void) {
    ui_draw(&ui);
    if (page != APPEARANCE) return;
    struct canvas c = { ui.pixels, ui.width, ui.height, ui.width };
    for (int i = 0; i < ACCENTS; i++) {         /* the colour itself, after its name */
        const struct ui_widget *w = &accent_radios[i];
        canvas_round(&c, w->x + w->w + 4, w->y + (w->h - SWATCH) / 2, SWATCH, SWATCH, SWATCH / 2,
                     (uint32_t)strtoul(accents[i].colour + 1, NULL, 16), 255);
    }
    window_update(ui.window, 0, 0, ui.width, ui.height);
}

static void show_page(enum page now) {
    page = now;
    pages.selected = (int)now;
    heading.label = page_names[now];
    if (now == ABOUT) describe_machine();
    for (size_t i = 0; i < ON_PAGES; i++) on_pages[i].widget->hidden = on_pages[i].page != now;
    draw();
}

static void place(void) {
    ui_place(&pages, 12, 12, SIDE_W, H - 24);
    ui_place(&heading, X, 12, PAGE_W, 24);
    ui_place(&colours, X, 48, 80, 22);
    ui_place(&light, X + 90, 48, 90, 22);
    ui_place(&dark, X + 190, 48, 90, 22);
    ui_place(&accent, X, 84, 80, 22);
    for (int i = 0; i < ACCENTS; i++) ui_place(&accent_radios[i], X + 90 + i % 2 * 150, 84 + i / 2 * 28, 110, 22);
    ui_place(&text_label, X, 178, 80, 22);
    ui_place(&text_size, X + 90, 178, 160, 22);
    ui_place(&text_sample, X + 264, 178, 100, 22);
    ui_place(&motion, X, 216, PAGE_W, 22);
    ui_place(&about_pictures, X, 44, PAGE_W, 40);
    ui_place(&pictures, X, 92, 260, 200);
    ui_place(&icons, X, 306, PAGE_W, 22);
    ui_place(&volume_label, X, 48, 60, 22);
    ui_place(&volume, X + 70, 48, 220, 22);
    ui_place(&volume_text, X + 304, 48, 110, 22);
    ui_place(&try_it, X, 86, 130, 28);
    ui_place(&quiet, X, 48, PAGE_W, 22);
    ui_place(&try_notice, X, 84, 110, 28);
    ui_place(&about, X, 48, PAGE_W, 9 * UI_LINE_H);
}

/* ---- Changing it ------------------------------------------------------------------------------- */

/* The desktop answers with EVENT_THEME, and then everything is drawn again. */
static void save(const char *file, const char *name, const char *value) {
    if (setting_set(file, name, value) == 0 && settings_changed() == 0) return;
    notify("Settings", strerror(errno), "settings");
}

static void save_volume(void) {
    char text[8];
    volume_unsaved = false;
    snprintf(text, sizeof(text), "%d", volume.value);
    save(DESKTOP_FILE, "volume", text);
}

static void changed(const struct ui_widget *w) {
    char text[8];
    if (w == &light || w == &dark) save(THEME_FILE, "base", dark.value ? "dark" : "light");
    for (int i = 0; i < ACCENTS; i++) if (w == &accent_radios[i]) save(THEME_FILE, "accent", accents[i].colour);
    if (w == &text_size && text_size.value != theme()->text_size) {
        snprintf(text, sizeof(text), "%d", text_size.value);
        save(THEME_FILE, "text_size", text);
    }
    if (w == &motion) save(DESKTOP_FILE, "animations", motion.value ? "on" : "off");
    if (w == &icons) save(DESKTOP_FILE, "icons", icons.value ? "on" : "off");
    if (w == &quiet) save(DESKTOP_FILE, "quiet", quiet.value ? "on" : "off");
    if (w == &volume) {                         /* heard at once, and saved when the slider rests */
        volume_set(volume.value);
        volume_unsaved = true;
        show_volume();
        ui_redraw(&ui, &volume_text);
    }
}

static void play_sound(void) {
    struct spawn_request r = { "/bin/play", "/sounds/tone.wav", { -1, -1, -1 }, 0 };
    if (spawn(&r) < 0) notify("Settings", "There is no program to play a sound.", "settings");
}

/* settings [PAGE] */
int main(int argc, char **argv) {
    enum page first = APPEARANCE;
    for (int i = 0; argc > 1 && i < PAGES; i++) if (strcasecmp(argv[1], page_names[i]) == 0) first = (enum page)i;
    if (ui_open(&ui, "Settings", W, H, 0) < 0) {
        fprintf(stderr, "settings: no desktop\n");
        return 1;
    }
    about_pictures.label = "What is behind the windows. The pictures are in " PICTURES ".";
    for (int i = 0; i < ACCENTS; i++) accent_radios[i] = (struct ui_widget)UI_RADIO_INIT(accents[i].label, 2, 0);
    ui_list_set(&pages, page_names, PAGES);
    find_pictures();
    ui_add(&ui, &pages);
    ui_add(&ui, &heading);
    for (size_t i = 0; i < ON_PAGES; i++) ui_add(&ui, on_pages[i].widget);
    place();
    look();
    show_page(first);
    ui_focus(&ui, &pages);
    for (;;) {
        struct ui_action a = ui_wait(&ui, volume_unsaved ? 400 : 60000);
        while (waitpid(-1, NULL, WNOHANG) > 0) { }      /* the sounds */
        if (a.kind == UI_CLOSED) break;
        if (volume_unsaved && a.kind == UI_NOTHING) save_volume();
        if (a.kind == UI_NOTHING && page == ABOUT) show_page(ABOUT);
        if (a.kind == UI_THEME) {
            look();
            draw();
        }
        if ((a.kind == UI_SELECTED || a.kind == UI_OPENED) && a.widget == &pages) show_page((enum page)a.id);
        if (a.kind == UI_SELECTED && a.widget == &pictures) save(DESKTOP_FILE, "wallpaper", picture_paths[a.id]);
        if (a.kind == UI_CHANGED) changed(a.widget);
        if (a.kind == UI_CLICKED && a.widget == &try_it) play_sound();
        if (a.kind == UI_CLICKED && a.widget == &try_notice) notify("Settings", "This is what a notification looks like.", "settings");
    }
    if (volume_unsaved) save_volume();
    ui_close(&ui);
    return 0;
}
