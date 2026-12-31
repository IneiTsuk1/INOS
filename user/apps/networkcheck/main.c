/* Network: how this machine is connected, a check that says what is wrong,
   and asking one machine to answer (ping) or for its address. */
#include "network.h"
#include "admin.h"
#include "canvas.h"
#include "dialog.h"
#include "font.h"
#include "theme.h"
#include "ui.h"

#define PAD      12
#define GAP      8
#define CARD_H   124
#define BUTTON_H 30
#define LOOK_MS  1000
#define BUSY_MS  100
#define MINT     RGB(113, 214, 189)
#define CTRL(c)  ((c) & 0x1F)

static struct ui ui;
static void draw_card(struct canvas *c, const struct ui_widget *w);
static struct ui_widget card_view = UI_DRAWING_INIT(draw_card);
static struct ui_widget check_it = UI_BUTTON_INIT("Check the network"), renew = UI_BUTTON_INIT("New address");
static struct ui_widget host = UI_TEXTBOX_INIT, ping_it = UI_BUTTON_INIT("Ping"), look_up = UI_BUTTON_INIT("Look up");
static struct ui_widget host_label = UI_LABEL_INIT("Machine"), list = UI_ICONS_INIT(UI_VIEW_ROWS), advice = UI_LABEL_INIT("");

static struct network_state card;
static struct line lines[MOST_LINES];
static const char *names[MOST_LINES], *icons[MOST_LINES], *notes[MOST_LINES];
static char advice_words[200];
static bool was_asking;

/* ---- What is shown ---------------------------------------------------------------------- */

static void draw_card(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    int size = th->text_size, line = font_height(size) + 5, half = c->width / 2;
    bool good = card.there && card.linked && card.address[0];
    const char *state = !card.there ? "No network card" : !card.linked ? "The cable is not connected" :
                        !card.address[0] ? "Connected, but without an address" : "Connected";
    (void)w;
    canvas_round(c, 0, 0, c->width, c->height, 8, th->button, 255);
    canvas_round(c, 1, 1, c->width - 2, c->height - 2, 7, th->field, 255);
    int y = 12, high = font_height(size + 3);
    canvas_round(c, 14, y + (high - 12) / 2, 12, 12, 6, good ? MINT : th->alert, 255);
    font_draw_in(c, 36, y, c->width - 50, state, th->ink, size + 3);
    if (!card.there) return;
    char frames[64], lease[32];
    snprintf(frames, sizeof(frames), "%lu out, %lu in", card.sent, card.received);
    if (card.lease >= 7200) snprintf(lease, sizeof(lease), "for %u hours", card.lease / 3600);
    else if (card.lease) snprintf(lease, sizeof(lease), "for %u minutes", card.lease / 60);
    else snprintf(lease, sizeof(lease), "built in");
    const struct { const char *name, *value; } facts[] = {
        { "Address", card.address }, { "Router", card.router }, { "Name server", card.dns },
        { "Lent", card.address[0] ? lease : "" }, { "Card", card.mac }, { "Packets", frames },
    };
    y += high + 10;
    for (int i = 0; i < 6; i++) {
        int x = 14 + i / 3 * (half - 6), at = y + i % 3 * line;
        font_draw_in(c, x, at, 84, facts[i].name, th->dim, size);
        font_draw_in(c, x + 88, at, half - 104, facts[i].value[0] ? facts[i].value : "None", th->ink, size);
    }
}

static void fill_list(void) {
    static const char *const marks[] = { [WAITING] = "mark-wait", [GOOD] = "mark-good", [BAD] = "mark-bad", [PLAIN] = "mark-wait" };
    int count = answers(lines, MOST_LINES, advice_words, sizeof(advice_words));
    for (int i = 0; i < count; i++) {
        names[i] = lines[i].text;
        icons[i] = marks[lines[i].verdict];
        notes[i] = lines[i].note;
    }
    list.items = names;
    list.icons = icons;
    list.notes = notes;
    list.count = count;
    if (list.selected >= count) list.selected = -1;
    was_asking = asking();
    advice.label = advice_words[0] ? advice_words : was_asking ? "Asking..." :
                   count ? "" : "The check goes from the network card to the internet, and says where it stops.";
    check_it.label = was_asking ? "Stop" : "Check the network";
    renew.disabled = was_asking || !card.there;
    ping_it.disabled = look_up.disabled = was_asking;
}

static void refresh(void) {
    network_look(&card);
    fill_list();
}

/* ---- What can be done -------------------------------------------------------------------- */

static void start(enum question what) {
    const char *name = ui_text(&host);
    while (*name == ' ') name++;
    if (what != CHECK && *name == '\0') {
        dialog_message(&ui, "Which machine?", "Type its name or address, such as example.com or 10.0.2.2.");
        return;
    }
    if (!ask(what, name) && !asking()) dialog_message(&ui, "Not started", strerror(errno));
    list.top = 0;
    list.selected = -1;
}

static void new_address(void) {
    char said[200];
    enum admin_result result = admin_run(&ui, "Ask the network for a new address. Connections that are open may end.", "/bin/dhcp", said, sizeof(said));
    if (result == ADMIN_FAILED) dialog_message(&ui, "No new address", said[0] ? said : "It did not work.");
    if (result != ADMIN_DONE) return;
    network_look(&card);
    char text[80];
    snprintf(text, sizeof(text), "This machine has the address %s.", card.address);
    dialog_message(&ui, "New address", text);
}

/* ---- The window ---------------------------------------------------------------------------- */

static void place(void) {
    int wide = ui.width - 2 * PAD, y = PAD;
    ui_place(&card_view, PAD, y, wide, CARD_H);
    y += CARD_H + GAP;
    ui_place(&check_it, PAD, y, 160, BUTTON_H);
    ui_place(&renew, PAD + 160 + GAP, y, 120, BUTTON_H);
    y += BUTTON_H + PAD;
    ui_place(&host_label, PAD + 2, y + 5, 62, 22);
    ui_place(&host, PAD + 66, y, wide - 66 - 2 * (84 + GAP), BUTTON_H);
    ui_place(&ping_it, PAD + wide - 2 * 84 - GAP, y, 84, BUTTON_H);
    ui_place(&look_up, PAD + wide - 84, y, 84, BUTTON_H);
    y += BUTTON_H + GAP;
    int words = 2 * UI_LINE_H + 4;
    ui_place(&list, PAD, y, wide, ui.height - y - words - PAD);
    ui_place(&advice, PAD + 2, ui.height - words - 4, wide - 4, words);
}

int main(void) {
    if (ui_open(&ui, "Network", 560, 500, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "networkcheck: no desktop\n");
        return 1;
    }
    struct ui_widget *all[] = { &check_it, &renew, &host_label, &host, &ping_it, &look_up, &list, &card_view, &advice };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    refresh();
    if (card.router[0]) ui_text_set(&host, card.router);
    place();
    ui_draw(&ui);
    for (;;) {
        struct ui_action a = ui_wait(&ui, was_asking ? BUSY_MS : LOOK_MS);
        if (a.kind == UI_CLOSED || (a.kind == UI_KEY && a.key == CTRL('Q'))) break;
        if (a.kind == UI_RESIZED) place();
        if (a.kind == UI_CLICKED && a.widget == &check_it) {
            if (asking()) ask_stop();
            else start(CHECK);
        }
        if (a.kind == UI_ENTERED || (a.kind == UI_CLICKED && a.widget == &ping_it)) start(PING);
        if (a.kind == UI_CLICKED && a.widget == &look_up) start(LOOK_UP);
        if (a.kind == UI_CLICKED && a.widget == &renew) new_address();
        if (ui.held >= 0 || (a.kind != UI_NOTHING && a.kind != UI_CLICKED && a.kind != UI_ENTERED && a.kind != UI_RESIZED)) continue;
        refresh();
        ui_draw(&ui);
    }
    ui_close(&ui);
    return 0;
}
