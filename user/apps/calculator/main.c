/* Calculator: type a sum, or press the buttons. What was worked out stays in
   the list: a click takes the answer from there.
   `app run calculator`, or `app run calculator SUM` to print the answer. */
#include "libc.h"
#include "settings.h"
#include "sum.h"
#include "ui.h"

#define W       332
#define H       452
#define PAD     12
#define GAP     6
#define COLUMNS 5
#define KEYS    25
#define KEY_H   34
#define KEYS_Y  (H - PAD - KEYS / COLUMNS * (KEY_H + GAP) + GAP)
#define KEPT    50
#define LINE    180
#define ESCAPE  27

/* What each button puts in the sum; or it is one of those that do something. */
static const char *const labels[KEYS] = {
    "C",  "(", ")", "⌫", "÷",
    "7",  "8", "9", "√",  "×",
    "4",  "5", "6", "^",  "−",
    "1",  "2", "3", "%",  "+",
    "0",  ".", "π", "ans", "=",
};

static struct ui ui;
static struct ui_widget keys[KEYS], history = UI_LIST_INIT, sum = UI_TEXTBOX_INIT, answer = UI_LABEL_INIT("");
static struct ui_widget degrees = UI_CHECKBOX_INIT("Degrees", 0);
static char lines[KEPT][LINE], values[KEPT][32], shown[64];
static const char *items[KEPT];
static int kept;
static double last;                     /* the answer before: "ans" */
static bool fresh;                      /* the sum is an answer: a number starts a new one */

static void write_number(char *out, size_t size, double x) {
    snprintf(out, size, "%.12g", x);
}

/* While it is typed: the answer so far, if there is one. */
static void show_answer(bool complain) {
    double x;
    const char *text = ui_text(&sum), *problem = text[strspn(text, " ")] ? sum_of(text, last, degrees.value, &x) : "";
    if (problem == NULL) {
        strcpy(shown, "= ");
        write_number(shown + 2, sizeof(shown) - 2, x);
    } else {
        snprintf(shown, sizeof(shown), "%s", complain ? problem : "");
    }
    answer.label = shown;
    ui_redraw(&ui, &answer);
}

/* Ctrl+Z brings back what was there. */
static void set_sum(const char *text, int cursor) {
    ui_text_replace(&sum, 0, (int)strlen(ui_text(&sum)), text);
    ui_text_select(&sum, cursor, cursor);
    ui_redraw(&ui, &sum);
}

/* Put this at the cursor, in the place of what is selected. */
static void put(const char *what) {
    char text[UI_TEXT_MAX * 2];
    const char *now = ui_text(&sum);
    int from = sum.cursor < sum.anchor ? sum.cursor : sum.anchor, to = sum.cursor + sum.anchor - from;
    if (snprintf(text, sizeof(text), "%.*s%s%s", from, now, what, now + to) >= UI_TEXT_MAX) return;
    set_sum(text, from + (int)strlen(what));
}

static bool starts_new(char c) {
    return isalnum((unsigned char)c) || c == '.' || c == '(';
}

static void work_out(void) {
    double x;
    const char *text = ui_text(&sum);
    if (text[strspn(text, " ")] == '\0' || fresh) return;
    if (sum_of(text, last, degrees.value, &x)) {
        show_answer(true);
        return;
    }
    if (kept == KEPT) {                         /* the oldest goes */
        memmove(lines, lines + 1, sizeof(lines) - sizeof(lines[0]));
        memmove(values, values + 1, sizeof(values) - sizeof(values[0]));
        kept--;
    }
    write_number(values[kept], sizeof(values[kept]), x);
    snprintf(lines[kept], LINE, "%s = %s", text, values[kept]);
    kept++;
    last = x;
    ui_list_set(&history, items, kept);
    ui_choose(&history, kept - 1);
    ui_redraw(&ui, &history);
    set_sum(values[kept - 1], (int)strlen(values[kept - 1]));
    fresh = true;
    shown[0] = '\0';
    ui_redraw(&ui, &answer);
}

/* The text box took a key. After an answer, a number starts a new sum, and
   "+ 1" goes on with it. */
static void typed(void) {
    const char *text = ui_text(&sum), *equals = strchr(text, '=');
    if (equals) {                               /* as good as Enter */
        char rest[UI_TEXT_MAX];
        int at = (int)(equals - text);
        snprintf(rest, sizeof(rest), "%.*s%s", at, text, equals + 1);
        ui_text_set(&sum, rest);                /* without the '=', also for Ctrl+Z */
        ui_text_select(&sum, at, at);
        work_out();
        return;
    }
    size_t n = strlen(values[kept > 0 ? kept - 1 : 0]);
    if (fresh && kept > 0 && strncmp(text, values[kept - 1], n) == 0 && strlen(text) == n + 1 && starts_new(text[n])) {
        char first[2] = { text[n], '\0' };
        ui_text_set(&sum, first);
        ui_redraw(&ui, &sum);
    }
    fresh = false;
    show_answer(false);
}

static void clear(void) {
    set_sum("", 0);
    fresh = false;
    show_answer(false);
}

static void press(int i) {
    const char *what = labels[i];
    if (strcmp(what, "C") == 0) clear();
    else if (strcmp(what, "=") == 0) work_out();
    else if (strcmp(what, "⌫") == 0) {
        if (sum.cursor == sum.anchor && sum.cursor > 0) {
            do sum.anchor--; while (sum.anchor > 0 && (ui_text(&sum)[sum.anchor] & 0xC0) == 0x80);
        }
        put("");
        fresh = false;
        show_answer(false);
    } else {
        if (fresh && (starts_new(*what) || strcmp(what, "π") == 0 || strcmp(what, "√") == 0)) set_sum("", 0);
        fresh = false;
        put(what);
        show_answer(false);
    }
    ui_focus(&ui, &sum);
}

int main(int argc, char **argv) {
    if (argc > 1) {                             /* without a window */
        double x;
        const char *problem = sum_of(argv[1], 0, 0, &x);
        if (problem) fprintf(stderr, "calculator: %s\n", problem);
        else printf("%.12g\n", x);
        return problem != NULL;
    }
    if (ui_open(&ui, "Calculator", W, H, 0) < 0) {
        fprintf(stderr, "calculator: no desktop\n");
        return 1;
    }
    for (int i = 0; i < KEPT; i++) items[i] = lines[i];
    char saved[8];
    degrees.value = app_setting_get("degrees", saved, sizeof(saved)) && strcmp(saved, "on") == 0;
    ui_add(&ui, &sum);
    for (int i = 0; i < KEYS; i++) {
        int wide = (W - 2 * PAD - (COLUMNS - 1) * GAP) / COLUMNS;
        keys[i] = (struct ui_widget)UI_BUTTON_INIT(labels[i]);
        ui_place(&keys[i], PAD + i % COLUMNS * (wide + GAP), KEYS_Y + i / COLUMNS * (KEY_H + GAP), wide, KEY_H);
        ui_add(&ui, &keys[i]);
    }
    ui_add(&ui, &history);
    ui_add(&ui, &answer);
    ui_add(&ui, &degrees);
    int y = KEYS_Y - 30;
    ui_place(&answer, PAD + 4, y, W - 2 * PAD - 100, 24);
    ui_place(&degrees, W - PAD - 88, y, 88, 24);
    ui_place(&sum, PAD, y - 36, W - 2 * PAD, 30);
    ui_place(&history, PAD, PAD, W - 2 * PAD, y - 36 - GAP - PAD);
    ui_draw(&ui);
    for (;;) {
        struct ui_action a = ui_wait(&ui, 60000);
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_ENTERED) work_out();
        if (a.kind == UI_CHANGED && a.widget == &sum) typed();
        if (a.kind == UI_CHANGED && a.widget == &degrees) {
            show_answer(false);
            app_setting_set("degrees", degrees.value ? "on" : "off");    /* for the next time */
        }
        if (a.kind == UI_CLICKED) press((int)(a.widget - keys));
        if (a.kind == UI_OPENED && a.widget == &history) {
            if (fresh) set_sum("", 0);
            fresh = false;
            put(values[a.id]);
            show_answer(false);
            ui_focus(&ui, &sum);
        }
        if (a.kind == UI_KEY && a.key == ESCAPE) clear();
    }
    ui_close(&ui);
    return 0;
}
