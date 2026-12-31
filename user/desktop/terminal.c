/* terminal [PROGRAM [ARGS...]]: a terminal window, running /bin/sh or the
   program given. It has the master end of a pseudo-terminal: it writes the
   keys there, and draws what the programs print, with the usual escape
   codes (cursor movement, erasing, colours). Page Up, Page Down and the
   mouse wheel look back through earlier output. Dragging selects text (a
   double click a word), Ctrl+Shift+C copies it and Ctrl+Shift+V pastes:
   without Shift, these keys are for the program. Selected text can be
   dragged to another window, and what is dropped here is typed. The window
   closes when the program ends. */
#include "libc.h"
#include "gui.h"
#include "canvas.h"
#include "display_protocol.h"
#include "poll.h"
#include "pty.h"
#include "utf8.h"

#define CELL_W CANVAS_TEXT_W
#define CELL_H CANVAS_TEXT_H
#define HISTORY 1000                /* lines kept, those on the screen included */
#define MAX_COLUMNS 512
#define MAX_ROWS 256
#define FOREGROUND 16               /* an index in `palette`: the normal colours */
#define BACKGROUND 17
#define INVERSE 1
#define BOLD 2

struct cell { uint16_t c; uint8_t ink, paper, style; };

static const uint32_t palette[18] = {
    RGB(15, 23, 42), RGB(220, 38, 38), RGB(34, 197, 94), RGB(202, 138, 4),
    RGB(59, 130, 246), RGB(192, 38, 211), RGB(8, 145, 178), RGB(203, 213, 225),
    RGB(100, 116, 139), RGB(248, 113, 113), RGB(134, 239, 172), RGB(253, 224, 71),
    RGB(147, 197, 253), RGB(240, 171, 252), RGB(103, 232, 249), RGB(255, 255, 255),
    RGB(237, 242, 250), RGB(16, 24, 39),        /* Frost on Midnight */
};

static int window, master;
static struct canvas canvas;
static int columns = 80, rows = 24;

/* The text: a ring of lines. `top` is the number of the line on the
   screen's first row; line n is at lines[n % HISTORY]. */
static struct cell (*lines)[MAX_COLUMNS];
static long top, oldest;
static int looking_back;            /* how many lines up we are looking */
static int cursor_x, cursor_y;      /* cursor_x may be `columns`: the next character wraps */
static int saved_x, saved_y;
static bool cursor_shown = true;
static struct cell pen = { ' ', FOREGROUND, BACKGROUND, 0 };
static bool dirty[MAX_ROWS];        /* rows to draw again */

/* A place in the text, between two characters: `line` counts as `top` does,
   so it stays with the text when that scrolls. */
struct place { long line; int column; };
static struct place selected_from, selected_to;     /* the same: nothing is selected */
static bool selecting;              /* the button is still down */
static bool may_drag;               /* the button went down on what is selected */

static struct cell *line_at(long number) {
    return lines[number % HISTORY];
}

static void dirty_all(void) {
    memset(dirty, true, sizeof(dirty));
}

static void clear_cells(long line, int from, int to) {
    struct cell blank = { ' ', FOREGROUND, pen.paper, 0 };
    for (int x = from; x < to; x++) line_at(line)[x] = blank;
}

/* A line that comes into use is empty all the way: the window may get wider. */
static void new_line(long line) {
    struct cell blank = { ' ', FOREGROUND, BACKGROUND, 0 };
    for (int x = 0; x < MAX_COLUMNS; x++) line_at(line)[x] = blank;
}

/* ---- What is selected ---------------------------------------------------------------- */

static bool is_before(struct place a, struct place b) {
    return a.line < b.line || (a.line == b.line && a.column < b.column);
}

/* In order. False if there is none. */
static bool selection(struct place *from, struct place *to) {
    bool forwards = is_before(selected_from, selected_to);
    *from = forwards ? selected_from : selected_to;
    *to = forwards ? selected_to : selected_from;
    if (from->line < oldest) *from = (struct place){ oldest, 0 };   /* the start has been forgotten */
    return is_before(*from, *to);
}

static void select_none(void) {
    if (selected_from.line == selected_to.line && selected_from.column == selected_to.column) return;
    selected_from = selected_to;
    dirty_all();
}

/* The text of line `line` from one column to another, as UTF-8, without the
   spaces that only fill the line. */
static size_t line_text(long line, int from, int to, char *out) {
    const struct cell *cells = line_at(line);
    size_t n = 0;
    while (to > from && cells[to - 1].c == ' ') to--;
    for (int x = from; x < to; x++) n += (size_t)utf8_put(out + n, cells[x].c);
    return n;
}

/* On the heap, or NULL if there is none. */
static char *selected_text(size_t *length) {
    struct place from, to;
    if (!selection(&from, &to)) return NULL;
    char *text = malloc((size_t)(to.line - from.line + 1) * ((size_t)columns * 3 + 2));
    if (text == NULL) return NULL;
    size_t n = 0;
    for (long line = from.line; line <= to.line; line++) {
        n += line_text(line, line == from.line ? from.column : 0, line == to.line ? to.column : columns, text + n);
        if (line < to.line) text[n++] = '\n';
    }
    *length = n;
    return text;
}

static void copy_selection(void) {
    size_t n;
    char *text = selected_text(&n);
    if (text && n > 0) clipboard_copy(window, text, n);
    free(text);
}

static void drag_selection(void) {
    size_t n;
    char *text = selected_text(&n);
    char label[4 * 32 + 1];
    size_t shown = 0;                           /* its first words */
    for (size_t next; text && shown < n && text[shown] != '\n' && (next = utf8_after(text, shown)) <= 32; ) shown = next;
    snprintf(label, sizeof(label), "%.*s", (int)shown, text ? text : "");
    if (text && n > 0) drag_start(window, DRAG_TEXT, text, n, label);
    free(text);
}

/* ---- Drawing ------------------------------------------------------------------------ */

static void draw_row(int row) {
    long number = top - looking_back + row;
    const struct cell *line = line_at(number);
    struct place from, to;
    bool any = selection(&from, &to);
    for (int x = 0; x < columns; x++) {
        struct cell c = line[x];
        int ink = c.ink, paper = c.paper;
        if ((c.style & BOLD) && ink < 8) ink += 8;
        bool cursor = cursor_shown && looking_back == 0 && row == cursor_y &&
                      x == (cursor_x < columns ? cursor_x : columns - 1);
        struct place here = { number, x };
        if (any && !is_before(here, from) && is_before(here, to)) {
            canvas_glyph(&canvas, x * CELL_W, row * CELL_H, c.c, palette[BACKGROUND], palette[FOREGROUND]);
            continue;
        }
        if (!(c.style & INVERSE) != !cursor) {
            int swap = ink;
            ink = paper;
            paper = swap;
        }
        canvas_glyph(&canvas, x * CELL_W, row * CELL_H, c.c, palette[ink], palette[paper]);
    }
}

static void draw_note(void) {
    char note[48];
    snprintf(note, sizeof(note), " %d lines back: Page Down returns ", looking_back);
    int w = canvas_text_width(note, 1), y = (rows - 1) * CELL_H;
    canvas_fill(&canvas, canvas.width - w, y, w, CELL_H, palette[FOREGROUND]);
    canvas_text(&canvas, canvas.width - w, y, note, palette[BACKGROUND], 1);
}

/* Draw the rows that changed, and show them: one part from the first to
   the last. */
static void show(void) {
    int first = rows, last = -1;
    if (looking_back) dirty[rows - 1] = true;   /* the note is there */
    for (int y = 0; y < rows; y++) {
        if (!dirty[y]) continue;
        draw_row(y);
        dirty[y] = false;
        if (first == rows) first = y;
        last = y;
    }
    if (last < 0) return;
    if (looking_back) draw_note();
    window_update(window, 0, first * CELL_H, columns * CELL_W, (last - first + 1) * CELL_H);
}

/* ---- What programs print --------------------------------------------------------------- */

static void line_feed(void) {
    dirty[cursor_y] = true;
    if (cursor_y + 1 < rows) {
        cursor_y++;
    } else {
        top++;
        if (top + rows - oldest > HISTORY) oldest = top + rows - HISTORY;
        new_line(top + rows - 1);
        dirty_all();
    }
    dirty[cursor_y] = true;
}

static void move_to(int x, int y) {
    dirty[cursor_y] = true;
    cursor_x = x < 0 ? 0 : x >= columns ? columns - 1 : x;
    cursor_y = y < 0 ? 0 : y >= rows ? rows - 1 : y;
    dirty[cursor_y] = true;
}

static void put_character(int c) {
    if (cursor_x >= columns) {
        cursor_x = 0;
        line_feed();
    }
    struct cell cell = pen;
    cell.c = c;
    line_at(top + cursor_y)[cursor_x++] = cell;
    dirty[cursor_y] = true;
}

#define MAX_NUMBERS 8
static enum { TEXT, ESCAPE, CODE } state;
static int numbers[MAX_NUMBERS], number_count;
static bool private_code;           /* ESC [ ? */

static void set_colours(void) {
    if (number_count == 0) numbers[number_count++] = 0;
    for (int i = 0; i < number_count; i++) {
        int n = numbers[i];
        if (n == 0) pen = (struct cell){ ' ', FOREGROUND, BACKGROUND, 0 };
        else if (n == 1) pen.style |= BOLD;
        else if (n == 7) pen.style |= INVERSE;
        else if (n == 22) pen.style &= (uint8_t)~BOLD;
        else if (n == 27) pen.style &= (uint8_t)~INVERSE;
        else if (n >= 30 && n <= 37) pen.ink = (uint8_t)(n - 30);
        else if (n == 39) pen.ink = FOREGROUND;
        else if (n >= 40 && n <= 47) pen.paper = (uint8_t)(n - 40);
        else if (n == 49) pen.paper = BACKGROUND;
        else if (n >= 90 && n <= 97) pen.ink = (uint8_t)(n - 90 + 8);
        else if (n >= 100 && n <= 107) pen.paper = (uint8_t)(n - 100 + 8);
    }
}

/* The end of ESC [ numbers LETTER. */
static void run_code(char letter) {
    int n = number_count > 0 ? numbers[0] : 0, count = n > 0 ? n : 1;
    int x = cursor_x < columns ? cursor_x : columns - 1;
    if (private_code) {
        if (n == 25 && (letter == 'h' || letter == 'l')) {
            cursor_shown = letter == 'h';
            dirty[cursor_y] = true;
        }
        return;
    }
    switch (letter) {
    case 'A': move_to(x, cursor_y - count); break;
    case 'B': move_to(x, cursor_y + count); break;
    case 'C': move_to(x + count, cursor_y); break;
    case 'D': move_to(x - count, cursor_y); break;
    case 'G': move_to(count - 1, cursor_y); break;
    case 'H': case 'f':
        move_to((number_count > 1 && numbers[1] > 0 ? numbers[1] : 1) - 1, count - 1);
        break;
    case 'J':
        if (n == 0) clear_cells(top + cursor_y, x, columns);
        if (n == 1) clear_cells(top + cursor_y, 0, x + 1);
        for (int y = 0; y < rows; y++) {
            if (n >= 2 || (n == 0 && y > cursor_y) || (n == 1 && y < cursor_y)) clear_cells(top + y, 0, columns);
        }
        if (n == 3) oldest = top;               /* and what scrolled away */
        dirty_all();
        break;
    case 'K':
        clear_cells(top + cursor_y, n == 0 ? x : 0, n == 1 ? x + 1 : columns);
        dirty[cursor_y] = true;
        break;
    case 'm': set_colours(); break;
    case 's': saved_x = x; saved_y = cursor_y; break;
    case 'u': move_to(saved_x, saved_y); break;
    }
}

/* The bytes of a character beyond ASCII come one at a time. */
static char partial[5];
static int partial_length, partial_wanted;

/* True if `c` was one of them. */
static bool part_of_character(uint8_t c) {
    if (partial_wanted > 0 && (c & 0xC0) != 0x80) {     /* the rest never came */
        partial_wanted = 0;
        put_character(UTF8_BAD);
    }
    if (c < 0x80) return false;
    if (partial_wanted == 0) {
        partial_length = 0;
        partial_wanted = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    }
    partial[partial_length++] = (char)c;
    if (partial_length < partial_wanted) return true;
    partial[partial_length] = '\0';
    partial_wanted = 0;
    const char *p = partial;
    int character = utf8_next(&p);
    put_character(character > 0xFFFF ? UTF8_BAD : character);
    return true;
}

static void print_byte(uint8_t c) {
    if (state == TEXT && part_of_character(c)) return;
    if (state == ESCAPE) {
        state = TEXT;
        if (c == '[') {
            state = CODE;
            number_count = 0;
            private_code = false;
        } else if (c == 'c') {                  /* start afresh */
            pen = (struct cell){ ' ', FOREGROUND, BACKGROUND, 0 };
            cursor_shown = true;
            for (int y = 0; y < rows; y++) new_line(top + y);
            move_to(0, 0);
            dirty_all();
        }
        return;
    }
    if (state == CODE && c >= ' ') {
        if (c >= '0' && c <= '9') {
            if (number_count == 0) numbers[number_count++] = 0;
            int *n = &numbers[number_count - 1];
            if (*n < 10000) *n = *n * 10 + (c - '0');
        } else if (c == ';') {
            if (number_count == 0) numbers[number_count++] = 0;     /* "[;5H": the first was left out */
            if (number_count < MAX_NUMBERS) numbers[number_count++] = 0;
        } else if (c == '?') {
            private_code = true;
        } else if (c >= '@' && c <= '~') {
            state = TEXT;
            run_code((char)c);
        }
        return;
    }
    switch (c) {
    case '\n': line_feed(); break;
    case '\r': move_to(0, cursor_y); break;
    case '\b': move_to((cursor_x < columns ? cursor_x : columns) - 1, cursor_y); break;
    case '\t': move_to((cursor_x / 8 + 1) * 8, cursor_y); break;
    case 27:   state = ESCAPE; break;
    default:
        if (c >= ' ' && c != 0x7F) put_character(c);
    }
}

/* ---- Looking back, and a new size ----------------------------------------------------------- */

static void look_back(int by) {
    long most = top - oldest;
    long want = (long)looking_back + by;
    if (want > most) want = most;
    if (want < 0) want = 0;
    if (want == looking_back) return;
    looking_back = (int)want;
    dirty_all();
}

static void tell_size(void) {
    struct winsize size = { (uint16_t)rows, (uint16_t)columns, (uint16_t)canvas.width, (uint16_t)canvas.height };
    ioctl(master, TIOCSWINSZ, &size);
}

static bool take_size(int width, int height) {
    if (window_resize(window, width, height) < 0) return false;
    uint32_t *pixels = window_map(window, width, height);
    if (pixels == NULL) return false;
    window_unmap(canvas.pixels, canvas.width, canvas.height);
    canvas = (struct canvas){ pixels, width, height, width };
    int new_rows = height / CELL_H < MAX_ROWS ? height / CELL_H : MAX_ROWS;
    columns = width / CELL_W < MAX_COLUMNS ? width / CELL_W : MAX_COLUMNS;
    looking_back = 0;
    select_none();
    if (cursor_y >= new_rows) {                 /* keep the cursor's line in view */
        top += cursor_y - (new_rows - 1);
        cursor_y = new_rows - 1;
    }
    if (new_rows > rows) {                      /* show more of the lines above */
        long more = new_rows - rows, can = top - oldest;
        if (more > can) more = can;
        top -= more;
        cursor_y += (int)more;
    }
    for (int y = cursor_y + 1; y < new_rows; y++) new_line(top + y);
    if (top + new_rows - oldest > HISTORY) oldest = top + new_rows - HISTORY;
    rows = new_rows;
    if (cursor_x > columns) cursor_x = columns;
    canvas_fill(&canvas, 0, 0, width, height, palette[BACKGROUND]);
    window_update(window, 0, 0, width, height);
    dirty_all();
    tell_size();
    return true;
}

/* ---- Keys --------------------------------------------------------------------------------------- */

static char *pending;               /* typed or pasted, and the pseudo-terminal had no room yet */
static size_t pending_length, pending_room;

static void add_pending(const char *bytes, size_t n) {
    if (pending_length + n > pending_room) {
        size_t room = pending_length + n + 256;
        char *bigger = room <= 2 * CLIPBOARD_MAX ? realloc(pending, room) : NULL;
        if (bigger == NULL) return;             /* the program does not read */
        pending = bigger;
        pending_room = room;
    }
    memcpy(pending + pending_length, bytes, n);
    pending_length += n;
}

static void send_pending(void) {
    if (pending_length == 0) return;
    ssize_t n = write(master, pending, pending_length);
    if (n <= 0) return;
    pending_length -= (size_t)n;
    memmove(pending, pending + n, pending_length);
}

/* What was pasted goes to the program as if it was typed: Enter for a new
   line, and no other control characters, which could do anything. */
static void type_text(char *text, size_t length) {
    if (text == NULL) return;
    look_back(-looking_back);
    size_t n = 0;
    for (size_t i = 0; i < length; i++) {
        char c = text[i];
        if (c == '\n') c = '\r';
        else if ((unsigned char)c < ' ' && c != '\t') continue;
        if (c == 0x7F) continue;
        text[n++] = c;
    }
    add_pending(text, n);
    free(text);
    send_pending();
}

/* The names of files, quoted for the shell, and without an Enter. A name
   with a control character in it is left out: it cannot be typed. */
static void type_files(char *names) {
    for (char *name = names, *next; *name; name = next) {
        next = name + strcspn(name, "\n");
        if (*next) *next++ = '\0';
        bool typable = *name != '\0';
        for (const char *p = name; *p; p++) if ((unsigned char)*p < ' ' || *p == 0x7F) typable = false;
        if (!typable) continue;
        add_pending("'", 1);
        for (const char *p = name; *p; p++) {
            if (*p == '\'') add_pending("'\\''", 4);
            else add_pending(p, 1);
        }
        add_pending("' ", 2);
    }
    look_back(-looking_back);
    send_pending();
}

static void dropped(int kind) {
    size_t length;
    char *text = drag_take(window, &length);
    if (text == NULL) return;
    if (kind != DRAG_TEXT && kind != DRAG_FILES) {
        free(text);
    } else if (kind == DRAG_TEXT) {
        type_text(text, length);
    } else {
        type_files(text);
        free(text);
    }
}

static bool in_word(uint16_t c) {
    return c > 0x7F || isalnum(c) || strchr("_-./~", c) != NULL;
}

static int last_buttons;

/* The mouse selects text, with the left button. */
static void mouse(const struct window_event *e) {
    static uint64_t last_press;
    static struct place last;
    bool down = e->buttons & MOUSE_LEFT, pressed = down && !(last_buttons & MOUSE_LEFT);
    static int press_x, press_y;
    last_buttons = e->buttons;
    if (may_drag && !pressed) {
        bool far = abs(e->x - press_x) > 4 || abs(e->y - press_y) > 4;
        if (down && !far) return;
        may_drag = false;
        if (down) drag_selection();             /* EVENT_DRAG_END is next */
        else select_none();                     /* it was only a click */
        return;
    }
    if (!down) selecting = false;
    if (!down || (!pressed && !selecting)) return;
    if (!pressed && e->y < 0) look_back(1);         /* dragging past the edges scrolls */
    if (!pressed && e->y >= rows * CELL_H) look_back(-1);
    int row = e->y < 0 ? 0 : e->y / CELL_H, column = e->x < 0 ? 0 : (e->x + CELL_W / 2) / CELL_W;
    if (row >= rows) row = rows - 1;
    if (column > columns) column = columns;
    struct place at = { top - looking_back + row, column };
    dirty_all();
    if (pressed && !(e->modifiers & INPUT_SHIFT)) {
        bool twice = uptime() - last_press < 400 && at.line == last.line && abs(at.column - last.column) <= 1;
        last_press = twice ? 0 : uptime();
        last = at;
        struct place from, to, on = { at.line, e->x / CELL_W };
        if (!twice && selection(&from, &to) && !is_before(on, from) && is_before(on, to)) {
            may_drag = true;
            press_x = e->x;
            press_y = e->y;
            return;
        }
        selected_from = selected_to = at;
        selecting = !twice;
        const struct cell *line = line_at(at.line);
        for (int x = e->x / CELL_W; twice && x < columns && in_word(line[x].c); x++) selected_to.column = x + 1;
        for (int x = e->x / CELL_W; twice && x >= 0 && x < columns && in_word(line[x].c); x--) selected_from.column = x;
        return;
    }
    selected_to = at;
    selecting = true;
}

static void type(int key, int modifiers) {
    if ((modifiers & INPUT_CTRL) && (modifiers & INPUT_SHIFT) && (key == ('C' & 0x1F) || key == ('V' & 0x1F))) {
        if (key == ('C' & 0x1F)) copy_selection();
        else clipboard_ask(window);
        return;
    }
    char one[5] = { 0 };
    const char *bytes = one;
    switch (key) {
    case '\n':       bytes = "\r"; break;
    case '\b':       bytes = "\x7f"; break;
    case KEY_UP:     bytes = "\x1b[A"; break;
    case KEY_DOWN:   bytes = "\x1b[B"; break;
    case KEY_RIGHT:  bytes = "\x1b[C"; break;
    case KEY_LEFT:   bytes = "\x1b[D"; break;
    case KEY_HOME:   bytes = "\x1b[H"; break;
    case KEY_END:    bytes = "\x1b[F"; break;
    case KEY_DELETE: bytes = "\x1b[3~"; break;
    case KEY_PAGE_UP:   look_back(rows / 2); return;
    case KEY_PAGE_DOWN: look_back(-(rows / 2)); return;
    default:
        if (key <= 0 || (key > 126 && key < 0xA0)) return;
        utf8_put(one, key);
    }
    look_back(-looking_back);
    select_none();
    add_pending(bytes, strlen(bytes));
    send_pending();
}

/* ---- Starting ------------------------------------------------------------------------------------- */

static void run_program(int slave, char **argv) {
    static char *shell[] = { "/bin/sh", NULL };
    setsid();
    ioctl(slave, TIOCSCTTY, 0);                 /* Ctrl+C is for us and what we start */
    for (int fd = 0; fd < 3; fd++) dup2(slave, fd);
    if (slave > 2) close(slave);
    close(master);
    close(window);
    setenv("TERM", "ansi", 1);
    setenv("PS1", "$PWD\\$ ", 0);
    if (argv[0] == NULL) argv = shell;
    execvp(argv[0], argv);
    fprintf(stderr, "terminal: %s: %s\n", argv[0], strerror(errno));
    sleep(3);                                   /* time to read it */
    _exit(127);
}

int main(int argc, char **argv) {
    (void)argc;
    window = window_create(columns * CELL_W, rows * CELL_H, "Terminal", WINDOW_RESIZABLE);
    uint32_t *pixels = window < 0 ? NULL : window_map(window, columns * CELL_W, rows * CELL_H);
    if (pixels == NULL) {
        print_error("terminal: no desktop (type desktop first)\n");
        return 1;
    }
    canvas = (struct canvas){ pixels, columns * CELL_W, rows * CELL_H, columns * CELL_W };
    lines = malloc(sizeof(*lines) * HISTORY);
    int slave;
    if (lines == NULL || openpty(&master, &slave, NULL, NULL, NULL) < 0) {
        perror("terminal");
        return 1;
    }
    for (int y = 0; y < rows; y++) new_line(y);
    dirty_all();
    show();
    tell_size();
    fcntl(master, F_SETFL, O_NONBLOCK);
    pid_t child = fork();
    if (child < 0) {
        perror("terminal: fork");
        return 1;
    }
    if (child == 0) run_program(slave, argv + 1);
    close(slave);

    for (;;) {
        struct pollfd fds[2] = { { .fd = window, .events = POLLIN },
                                 { .fd = master, .events = (short)(POLLIN | (pending_length ? POLLOUT : 0)) } };
        if (poll(fds, 2, 1000) < 0 && errno != EINTR) return 1;
        struct window_event e;
        while (window_event(window, &e, 0) == 1) {
            if (e.type == EVENT_CLOSE) return 0;        /* the shell gets SIGHUP */
            if (e.type == EVENT_KEY) type(e.key, e.modifiers);
            if (e.type == EVENT_MOUSE) mouse(&e);
            if (e.type == EVENT_WHEEL) look_back(-3 * e.wheel);
            if (e.type == EVENT_PASTE) {
                size_t length;
                char *text = clipboard_take(window, &length);
                type_text(text, length);
            }
            if (e.type == EVENT_DRAG) drag_accept(window, e.kind == DRAG_TEXT || e.kind == DRAG_FILES);
            if (e.type == EVENT_DROP) dropped(e.kind);
            if (e.type == EVENT_DRAG_END) last_buttons = 0;     /* the desktop saw it go up */
            if (e.type == EVENT_RESIZE) take_size(e.x, e.y);
        }
        send_pending();
        /* Take what there is, but show it now and then if it never ends. */
        uint8_t buffer[4096];
        ssize_t n = 0;
        for (int i = 0; i < 16 && (n = read(master, buffer, sizeof(buffer))) > 0; i++) {
            look_back(-looking_back);
            for (ssize_t j = 0; j < n; j++) print_byte(buffer[j]);
        }
        show();
        /* 0: nothing has the terminal open any more. The shell may also
           have ended while something it started goes on. */
        if (n == 0 || (n < 0 && waitpid(child, NULL, WNOHANG) == child)) return 0;
    }
}
