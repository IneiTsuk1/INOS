/* Mines: a click opens a field, and the right button puts a flag on it. A
   number says how many of the 8 fields around it have a mine. */
#include "libc.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"
#include "ui.h"

#define COLUMNS 12
#define ROWS    10
#define MINES   18
#define CELL    30
#define PAD     12
#define TOP_H   44

static struct ui ui;
static void draw_board(struct canvas *c, const struct ui_widget *w);
static struct ui_widget board = UI_DRAWING_INIT(draw_board), again = UI_BUTTON_INIT("New game"), status = UI_LABEL_INIT("");

static struct { bool mine, open, flag; } field[ROWS][COLUMNS];
static enum { FIRST, PLAYING, WON, LOST } state;        /* FIRST: the mines come after the first click */
static int at_x, at_y;                                  /* for the keys */
static bool keys_used;
static time_t started;
static int seconds;
static char said[60];

static bool on_board(int x, int y) {
    return x >= 0 && y >= 0 && x < COLUMNS && y < ROWS;
}

static int around(int x, int y) {
    int count = 0;
    for (int j = y - 1; j <= y + 1; j++) for (int i = x - 1; i <= x + 1; i++) count += on_board(i, j) && field[j][i].mine;
    return count;
}

static void draw_board(struct canvas *c, const struct ui_widget *w) {
    static const uint32_t colours[] = { 0, RGB(71, 139, 222), RGB(40, 150, 120), RGB(229, 72, 77), RGB(136, 118, 217),
                                        RGB(190, 110, 30), RGB(40, 150, 160), RGB(110, 110, 130), RGB(110, 110, 130) };
    const struct theme *th = theme();
    (void)w;
    canvas_fill(c, 0, 0, c->width, c->height, th->face);
    for (int y = 0; y < ROWS; y++) {
        for (int x = 0; x < COLUMNS; x++) {
            int px = x * CELL, py = y * CELL, middle = CELL / 2;
            bool shown = field[y][x].open || (state == LOST && field[y][x].mine);
            canvas_round(c, px + 1, py + 1, CELL - 2, CELL - 2, 6, shown ? th->field : th->pressed, 255);
            if (shown && field[y][x].mine) {
                canvas_round(c, px + middle - 7, py + middle - 7, 14, 14, 7, field[y][x].open ? RGB(229, 72, 77) : th->ink, 255);
            } else if (shown && around(x, y) > 0) {
                char number[2] = { (char)('0' + around(x, y)), '\0' };
                font_draw(c, px + (CELL - font_width(number, 15)) / 2, py + (CELL - font_height(15)) / 2, number, colours[around(x, y)], 15);
            } else if (field[y][x].flag) {
                canvas_fill(c, px + 11, py + 7, 2, 16, th->ink);
                for (int i = 0; i < 8; i++) canvas_fill(c, px + 13, py + 7 + i, i < 4 ? 2 * i + 2 : 2 * (8 - i), 1, th->accent);
            }
            if (keys_used && x == at_x && y == at_y) {
                canvas_fill(c, px + 6, py + CELL - 5, CELL - 12, 2, th->accent);
            }
        }
    }
}

static void say(void) {
    int flags = 0;
    for (int y = 0; y < ROWS; y++) for (int x = 0; x < COLUMNS; x++) flags += field[y][x].flag;
    if (state == PLAYING) seconds = (int)(time(NULL) - started);
    if (state == WON) snprintf(said, sizeof(said), "You found them all, in %d s", seconds);
    else if (state == LOST) snprintf(said, sizeof(said), "That was a mine");
    else snprintf(said, sizeof(said), "%d mines left   %d s", MINES - flags, seconds);
    status.label = said;
}

static void new_game(void) {
    memset(field, 0, sizeof(field));
    state = FIRST;
    seconds = 0;
}

/* Not at the first click, nor beside it. */
static void lay_mines(int x, int y) {
    for (int laid = 0; laid < MINES; ) {
        int i = rand() % COLUMNS, j = rand() % ROWS;
        if (field[j][i].mine || (abs(i - x) <= 1 && abs(j - y) <= 1)) continue;
        field[j][i].mine = true;
        laid++;
    }
}

/* Open a field, and if there is no mine around it, those beside it too. */
static void open_field(int x, int y) {
    struct { int x, y; } todo[ROWS * COLUMNS];
    int count = 0, closed = 0;
    if (state == WON || state == LOST || !on_board(x, y) || field[y][x].open || field[y][x].flag) return;
    if (state == FIRST) {
        lay_mines(x, y);
        state = PLAYING;
        started = time(NULL);
    }
    field[y][x].open = true;
    if (field[y][x].mine) {
        state = LOST;
        return;
    }
    todo[count].x = x;                          /* each goes in once: when it opens */
    todo[count++].y = y;
    while (count > 0) {
        x = todo[--count].x;
        y = todo[count].y;
        if (around(x, y) > 0) continue;
        for (int j = y - 1; j <= y + 1; j++) {
            for (int i = x - 1; i <= x + 1; i++) {
                if (!on_board(i, j) || field[j][i].open || field[j][i].flag) continue;
                field[j][i].open = true;
                todo[count].x = i;
                todo[count++].y = j;
            }
        }
    }
    for (int j = 0; j < ROWS; j++) for (int i = 0; i < COLUMNS; i++) closed += !field[j][i].open;
    if (closed == MINES) {
        seconds = (int)(time(NULL) - started);
        state = WON;
    }
}

static void put_flag(int x, int y) {
    if (state != WON && state != LOST && on_board(x, y) && !field[y][x].open) field[y][x].flag ^= true;
}

static void press_key(int key) {
    int x = at_x + (key == KEY_RIGHT) - (key == KEY_LEFT), y = at_y + (key == KEY_DOWN) - (key == KEY_UP);
    keys_used = true;
    if (on_board(x, y)) {
        at_x = x;
        at_y = y;
    }
    if (key == ' ' || key == '\n') open_field(at_x, at_y);
    if (key == 'f') put_flag(at_x, at_y);
    if (key == 'n') new_game();
}

int main(void) {
    if (ui_open(&ui, "Mines", 2 * PAD + COLUMNS * CELL, TOP_H + ROWS * CELL + PAD, 0) < 0) {
        fprintf(stderr, "mines: no desktop\n");
        return 1;
    }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    srand((unsigned)now.tv_nsec ^ (unsigned)now.tv_sec);
    ui_add(&ui, &board);
    ui_add(&ui, &again);
    ui_add(&ui, &status);
    ui_place(&board, PAD, TOP_H, COLUMNS * CELL, ROWS * CELL);
    ui_place(&again, ui.width - PAD - 92, 8, 92, 28);
    ui_place(&status, PAD + 2, 8, ui.width - 2 * PAD - 110, 28);
    say();
    ui_draw(&ui);
    for (;;) {
        struct ui_action a = ui_wait(&ui, 1000);
        if (a.kind == UI_CLOSED) break;
        if (a.kind == UI_CLICKED && a.widget == &board) open_field(a.x / CELL, a.y / CELL);
        if (a.kind == UI_CONTEXT && a.widget == &board) put_flag(a.x / CELL, a.y / CELL);
        if (a.kind == UI_CLICKED && a.widget == &again) {
            new_game();
            ui_focus(&ui, &board);
        }
        if (a.kind == UI_KEY) press_key(a.key);
        say();
        ui_redraw(&ui, &status);
        if (a.kind != UI_NOTHING) ui_redraw(&ui, &board);
    }
    ui_close(&ui);
    return 0;
}
