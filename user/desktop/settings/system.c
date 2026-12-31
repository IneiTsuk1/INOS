/* Settings: System, with Sound, Notifications, Storage and About; Network, and Apps.
   What the apps Network, Disks and Applications are for is only said in short here,
   with a card that opens them. */
#include "pages.h"
#include "apps.h"
#include "audio.h"
#include "machine.h"
#include "netinfo.h"
#include "settings.h"
#include "storage.h"

static void add_all(struct ui_widget *const *all, size_t count) {
    for (size_t i = 0; i < count; i++) ui_add(&ui, all[i]);
}
#define ADD(...) do { struct ui_widget *const all[] = { __VA_ARGS__ }; add_all(all, sizeof(all) / sizeof(all[0])); } while (0)

static bool clicked(const struct ui_action *a, const struct ui_widget *w) {
    return a->kind == UI_CLICKED && a->widget == w;
}

/* ---- System --------------------------------------------------------------------------------- */

static struct ui_widget to_sound = UI_CARD_OPENS_INIT("set-sound", "Sound", "How loud it is");
static struct ui_widget to_notices = UI_CARD_OPENS_INIT("set-bell", "Notifications", "Pop-ups, and quiet");
static struct ui_widget to_storage = UI_CARD_OPENS_INIT("disks", "Storage", "How full the disks are");
static struct ui_widget to_about = UI_CARD_OPENS_INIT("inos", "About", "The processor, the memory and the system");

static void system_add(void) {
    ADD(&to_sound, &to_notices, &to_storage, &to_about);
}

static void system_show(void) {
    page_card(&to_sound, NULL, 0, 0);
    page_card(&to_notices, NULL, 0, 0);
    page_card(&to_storage, NULL, 0, 0);
    page_card(&to_about, NULL, 0, 0);
}

static void system_act(const struct ui_action *a) {
    if (clicked(a, &to_sound)) page_open(PAGE_SOUND);
    if (clicked(a, &to_notices)) page_open(PAGE_NOTICES);
    if (clicked(a, &to_storage)) page_open(PAGE_STORAGE);
    if (clicked(a, &to_about)) page_open(PAGE_ABOUT);
}

const struct page system_page = { system_add, system_show, system_act, NULL };

/* ---- Sound ------------------------------------------------------------------------------------ */

static struct ui_widget volume_card = UI_CARD_INIT("set-sound", "Volume", ""), volume = UI_SLIDER_INIT(0, 100, 100);
static struct ui_widget try_card = UI_CARD_INIT("file-sound", "Try it", "Play a short sound"), try_it = UI_BUTTON_INIT("Play");
static char volume_words[32];
static bool unsaved;                    /* saved once the slider rests */

static void sound_add(void) {
    ADD(&volume_card, &volume, &try_card, &try_it);
}

static void say_volume(void) {
    if (volume.disabled) snprintf(volume_words, sizeof(volume_words), "There is no sound card");
    else snprintf(volume_words, sizeof(volume_words), volume.value ? "%d%%" : "Silent", volume.value);
    volume_card.note = volume_words;
}

static void sound_show(void) {
    int now = volume_get();
    unsaved = false;
    volume.disabled = try_it.disabled = now < 0;
    volume.value = now < 0 ? 0 : now;
    say_volume();
    page_card(&volume_card, &volume, 240, 24);
    page_card(&try_card, &try_it, 90, 28);
}

static void save_volume(void) {
    char text[8];
    if (!unsaved) return;
    unsaved = false;
    snprintf(text, sizeof(text), "%d", volume.value);
    page_save(DESKTOP_FILE, "volume", text);
}

static void sound_act(const struct ui_action *a) {
    if (a->kind == UI_NOTHING) save_volume();
    if (a->kind == UI_CHANGED && a->widget == &volume) {    /* heard at once */
        volume_set(volume.value);
        unsaved = true;
        page_soon(400);
        say_volume();
        ui_draw(&ui);
    }
    if (clicked(a, &try_it)) {
        struct spawn_request r = { "/bin/play", "/sounds/tone.wav", { -1, -1, -1 }, 0 };
        if (spawn(&r) < 0) notify("Settings", "There is no program to play a sound.", "settings");
    }
}

const struct page sound_page = { sound_add, sound_show, sound_act, save_volume };

/* ---- Notifications ------------------------------------------------------------------------------ */

static struct ui_widget quiet_card = UI_CARD_INIT("set-bell", "Quiet", "Do not pop up: only keep them in quick settings");
static struct ui_widget quiet = UI_SWITCH_INIT(0);
static struct ui_widget one_card = UI_CARD_INIT("settings", "Try it", "See what a notification looks like");
static struct ui_widget send_one = UI_BUTTON_INIT("Send one");

static void notices_add(void) {
    ADD(&quiet_card, &quiet, &one_card, &send_one);
}

static void notices_show(void) {
    quiet.value = setting_is_on(DESKTOP_FILE, "quiet", false);
    page_card(&quiet_card, &quiet, 40, 24);
    page_card(&one_card, &send_one, 90, 28);
}

static void notices_act(const struct ui_action *a) {
    if (a->kind == UI_CHANGED && a->widget == &quiet) page_save(DESKTOP_FILE, "quiet", quiet.value ? "on" : "off");
    if (clicked(a, &send_one)) notify("Settings", "This is what a notification looks like.", "settings");
}

const struct page notices_page = { notices_add, notices_show, notices_act, NULL };

/* ---- Storage --------------------------------------------------------------------------------------- */

#define MOST_VOLUMES 32
#define SHOWN        5

static struct ui_widget volume_cards[SHOWN], how_full[SHOWN];
static struct ui_widget to_disks = UI_CARD_OPENS_INIT("disks", "Open Disks", "Every disk, and how to take a USB stick out safely");
static char volume_titles[SHOWN][80], volume_notes[SHOWN][80];

static void amount(char *out, size_t size, uint64_t bytes) {
    double mb = (double)bytes / 1e6;
    if (mb < 9.95) snprintf(out, size, "%.1f MB", mb);
    else if (mb < 1000) snprintf(out, size, "%.0f MB", mb);
    else snprintf(out, size, "%.1f GB", mb / 1000);
}

static void storage_add(void) {
    for (int i = 0; i < SHOWN; i++) {
        volume_cards[i] = (struct ui_widget)UI_CARD_INIT("disks", volume_titles[i], volume_notes[i]);
        how_full[i] = (struct ui_widget)UI_PROGRESS_INIT(100);
        ui_add(&ui, &volume_cards[i]);
        ui_add(&ui, &how_full[i]);
    }
    ui_add(&ui, &to_disks);
}

static void storage_show(void) {
    static struct volume v[MOST_VOLUMES];
    int count = volumes_list(v, MOST_VOLUMES), shown = 0;
    for (int i = 0; i < count && shown < SHOWN; i++) {
        char used[24], room[24];
        if (!v[i].mounted) continue;
        volume_title(&v[i], volume_titles[shown], sizeof(volume_titles[0]));
        bool known = v[i].counted && v[i].room > 0;
        amount(used, sizeof(used), v[i].used);
        amount(room, sizeof(room), v[i].room);
        if (known) snprintf(volume_notes[shown], sizeof(volume_notes[0]), "%s of %s used, at %s", used, room, v[i].path);
        else snprintf(volume_notes[shown], sizeof(volume_notes[0]), "At %s", v[i].path);
        how_full[shown].value = known ? (int)(v[i].used * 100 / v[i].room) : 0;
        page_card(&volume_cards[shown], known ? &how_full[shown] : NULL, 160, 12);
        shown++;
    }
    page_card(&to_disks, NULL, 0, 0);
}

static void storage_act(const struct ui_action *a) {
    if (clicked(a, &to_disks)) page_start("disks");
    if (a->kind == UI_NOTHING) page_again();            /* a stick may have come */
}

const struct page storage_page = { storage_add, storage_show, storage_act, NULL };

/* ---- About ------------------------------------------------------------------------------------------- */

static struct ui_widget system_card = UI_CARD_INIT("inos", "INOS", ""), processor_card = UI_CARD_INIT("set-system", "Processor", "");
static struct ui_widget memory_card = UI_CARD_INIT("widgets", "Memory", ""), time_card = UI_CARD_INIT("clock", "Running for", "");
static char system_words[64], processor_words[100], memory_words[64], time_words[64];

static void about_add(void) {
    ADD(&system_card, &processor_card, &memory_card, &time_card);
}

static void about_show(void) {
    struct machine_info m;
    machine_describe(&m);
    unsigned long minutes = (unsigned long)m.up_s / 60;
    snprintf(system_words, sizeof(system_words), "%s", m.system);
    snprintf(processor_words, sizeof(processor_words), "%d x %s", m.cpus, m.processor[0] ? m.processor : "a kind that is not known");
    snprintf(memory_words, sizeof(memory_words), "%lu MiB, %lu MiB free", (unsigned long)(m.memory >> 20), (unsigned long)(m.memory_free >> 20));
    snprintf(time_words, sizeof(time_words), "%lu h %lu min, with %d threads now", minutes / 60, minutes % 60, m.threads);
    system_card.note = system_words;
    processor_card.note = processor_words;
    memory_card.note = memory_words;
    time_card.note = time_words;
    page_card(&system_card, NULL, 0, 0);
    page_card(&processor_card, NULL, 0, 0);
    page_card(&memory_card, NULL, 0, 0);
    page_card(&time_card, NULL, 0, 0);
}

static void about_act(const struct ui_action *a) {
    if (a->kind == UI_NOTHING) page_again();
}

const struct page about_page = { about_add, about_show, about_act, NULL };

/* ---- Network ------------------------------------------------------------------------------------------- */

static struct ui_widget net_card = UI_CARD_INIT("networkcheck", "", ""), names_card = UI_CARD_INIT("set-system", "Router and name server", "");
static struct ui_widget mac_card = UI_CARD_INIT("set-key", "Hardware address", "");
static struct ui_widget to_check = UI_CARD_OPENS_INIT("networkcheck", "Open Network", "Find out what is wrong, or ask for a new address");
static char net_words[64], names_words[64], mac_words[24];

static void network_add(void) {
    ADD(&net_card, &names_card, &mac_card, &to_check);
}

static void network_show(void) {
    struct network_state net;
    network_look(&net);
    bool connected = net.there && net.linked && net.address[0];
    net_card.label = connected ? "Connected" : "Not connected";
    if (connected) snprintf(net_words, sizeof(net_words), "This machine has the address %s", net.address);
    else snprintf(net_words, sizeof(net_words), "%s", !net.there ? "There is no network card" : !net.linked ? "The cable is not connected" :
                  "The network gave this machine no address");
    net_card.note = net_words;
    page_card(&net_card, NULL, 0, 0);
    if (connected) {
        snprintf(names_words, sizeof(names_words), "%s, %s", net.router[0] ? net.router : "none", net.dns[0] ? net.dns : "none");
        names_card.note = names_words;
        page_card(&names_card, NULL, 0, 0);
    }
    if (net.there) {
        snprintf(mac_words, sizeof(mac_words), "%s", net.mac);
        mac_card.note = mac_words;
        page_card(&mac_card, NULL, 0, 0);
    }
    page_card(&to_check, NULL, 0, 0);
}

static void network_act(const struct ui_action *a) {
    if (clicked(a, &to_check)) page_start("networkcheck");
    if (a->kind == UI_NOTHING) page_again();
}

const struct page network_page = { network_add, network_show, network_act, NULL };

/* ---- Apps --------------------------------------------------------------------------------------------------- */

static struct ui_widget to_apps = UI_CARD_OPENS_INIT("appmanager", "Installed apps", "");
static struct ui_widget to_defaults = UI_CARD_OPENS_INIT("file", "Default apps", "Which app opens each kind of file");
static char apps_words[80];

static void apps_add(void) {
    ADD(&to_apps, &to_defaults);
}

static void apps_show(void) {
    int count;
    free(apps_installed(&count));
    snprintf(apps_words, sizeof(apps_words), "%d now. Install, update and remove them", count);
    to_apps.note = apps_words;
    page_card(&to_apps, NULL, 0, 0);
    page_card(&to_defaults, NULL, 0, 0);
}

static void apps_act(const struct ui_action *a) {
    if (clicked(a, &to_apps)) page_start("appmanager");
    if (clicked(a, &to_defaults)) page_open(PAGE_DEFAULTS);
}

const struct page apps_page = { apps_add, apps_show, apps_act, NULL };
