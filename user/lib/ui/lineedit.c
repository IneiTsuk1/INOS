#include "lineedit.h"
#include "libc.h"
#include "poll.h"
#include "sys/ioctl.h"
#include "utf8.h"

#define CTRL_KEY(c) ((c) & 0x1F)
#define HISTORY 200
#define MATCHES 64
#define WORD_MAX 256

enum { K_UP = 256, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_DELETE, K_NONE, K_GONE };

static char *history[HISTORY];      /* oldest first */
static int history_count;

void line_history_add(const char *line) {
    if (line[0] == '\0' || (history_count && strcmp(history[history_count - 1], line) == 0)) return;
    char *copy = strdup(line);
    if (copy == NULL) return;
    if (history_count == HISTORY) {
        free(history[0]);
        memmove(history, history + 1, (HISTORY - 1) * sizeof(history[0]));
        history_count--;
    }
    history[history_count++] = copy;
}

/* ---- The terminal --------------------------------------------------------------- */

static struct termios normal;       /* how it was, while we read keys */

static bool keys_on(void) {
    struct termios keys;
    if (tcgetattr(0, &normal) < 0) return false;
    keys = normal;
    keys.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG);
    return tcsetattr(0, TCSADRAIN, &keys) == 0;
}

static void keys_off(void) {
    tcsetattr(0, TCSADRAIN, &normal);
}

bool line_can_edit(void) {
    struct termios now;
    if (!isatty(0) || !isatty(2) || !keys_on()) return false;
    bool took = tcgetattr(0, &now) == 0 && !(now.c_lflag & ICANON);
    keys_off();
    return took;
}

static int read_byte(void) {
    unsigned char c;
    for (;;) {
        ssize_t n = read(0, &c, 1);
        if (n == 1) return c;
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
}

/* Is another byte there already? A lone Esc has none after it. */
static bool more_waiting(void) {
    struct pollfd p = { .fd = 0, .events = POLLIN };
    return poll(&p, 1, 50) > 0;
}

static int read_key(void) {
    int c = read_byte();
    if (c < 0) return K_GONE;
    if (c != 27 || !more_waiting()) return c == '\r' ? '\n' : c == 0x7F ? '\b' : c;
    c = read_byte();
    if (c != '[' && c != 'O') return K_NONE;
    int number = 0;
    while ((c = read_byte()) >= 0 && c < '@') if (c >= '0' && c <= '9') number = (number * 10 + c - '0') % 1000;
    switch (c) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    case '~': return number == 3 ? K_DELETE : number == 1 ? K_HOME : number == 4 ? K_END : K_NONE;
    }
    return c < 0 ? K_GONE : K_NONE;
}

/* ---- The line being edited --------------------------------------------------------- */

static const char *prompt;          /* its last line */
static char *text;
static size_t capacity, length, cursor;

static void put(const char *s, size_t n) {
    while (n > 0) {
        ssize_t done = write(2, s, n);
        if (done <= 0) return;
        s += done;
        n -= (size_t)done;
    }
}

static void put_string(const char *s) {
    put(s, strlen(s));
}

/* How many columns a prompt takes: escape codes take none. */
static size_t shown_width(const char *s) {
    size_t n = 0;
    while (*s) {
        if (s[0] == 27 && s[1] == '[') {
            s += 2;
            while (*s && (*s < '@' || *s > '~')) s++;
            if (*s) s++;
        } else {
            n++;
            utf8_next(&s);
        }
    }
    return n;
}

/* Draw one row: the prompt, and as much of the line as fits with the
   cursor in view (a long line slides sideways). */
static void redraw_with(const char *before, const char *line, size_t n, size_t at) {
    struct winsize size;
    size_t columns = ioctl(2, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 ? size.ws_col : 80;
    size_t used = shown_width(before), room = columns > used + 9 ? columns - used - 1 : 8;
    /* In characters, each a column wide: where the cursor is, which one is
       the first shown. Then the bytes of those that fit. */
    size_t column = utf8_count(line, at), skip = column >= room ? column - room + 1 : 0;
    size_t first = 0, end;
    for (size_t i = 0; i < skip; i++) first = utf8_after(line, first);
    end = first;
    for (size_t i = 0; i < room && end < n; i++) end = utf8_after(line, end);
    if (end > n) end = n;
    char move[32];
    put("\r", 1);
    put_string(before);
    put(line + first, end - first);
    put_string("\x1b[K\r");
    if (used + column - skip > 0) {
        snprintf(move, sizeof(move), "\x1b[%zuC", used + column - skip);
        put_string(move);
    }
}

static void redraw(void) {
    text[length] = '\0';
    redraw_with(prompt, text, length, cursor);
}

static void insert(const char *s, size_t n) {
    if (n > capacity - length) n = capacity - length;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;      /* not half a character */
    memmove(text + cursor + n, text + cursor, length - cursor);
    memcpy(text + cursor, s, n);
    length += n;
    cursor += n;
}

/* A typed character: for one beyond ASCII, read the rest of its bytes. */
static void insert_typed(int first) {
    char bytes[5] = { (char)first };
    int more = first >= 0xF0 ? 3 : first >= 0xE0 ? 2 : first >= 0xC0 ? 1 : 0;
    if (first >= 0x80 && more == 0) return;
    for (int i = 1; i <= more; i++) {
        int c = read_byte();
        if ((c & 0xC0) != 0x80 || c < 0) return;
        bytes[i] = (char)c;
    }
    insert(bytes, (size_t)more + 1);
}

/* Take out what is between `from` and `to`; the cursor goes there. */
static void cut(size_t from, size_t to) {
    memmove(text + from, text + to, length - to);
    length -= to - from;
    cursor = from;
}

static void set_text(const char *s) {
    length = cursor = 0;
    insert(s, strlen(s));
}

/* ---- Tab ------------------------------------------------------------------------------ */

static char *matches[MATCHES];
static int match_count;
static const char *match_word;

static void add_match(const char *candidate) {
    if (match_count == MATCHES || strncmp(candidate, match_word, strlen(match_word)) != 0) return;
    for (int i = 0; i < match_count; i++) if (strcmp(matches[i], candidate) == 0) return;
    char *copy = strdup(candidate);
    if (copy) matches[match_count++] = copy;
}

static bool ends_word(char c) {
    return c == ' ' || c == ';' || c == '|' || c == '&' || c == '<' || c == '>' || c == '(';
}

static void complete(line_completer completer) {
    size_t start = cursor;
    char word[WORD_MAX];
    while (start > 0 && !ends_word(text[start - 1])) start--;
    if (completer == NULL || cursor - start >= sizeof(word)) return;
    memcpy(word, text + start, cursor - start);
    word[cursor - start] = '\0';
    size_t before = start;                      /* a command's name comes first, or after | ; & ( */
    while (before > 0 && text[before - 1] == ' ') before--;
    bool first = before == 0 || (ends_word(text[before - 1]) && text[before - 1] != '<' && text[before - 1] != '>');
    match_word = word;
    completer(word, first ? 0 : 1, add_match);
    if (match_count > 0) {
        size_t common = strlen(matches[0]), have = strlen(word);
        for (int i = 1; i < match_count; i++) {
            size_t j = 0;
            while (j < common && matches[i][j] == matches[0][j]) j++;
            common = j;
        }
        insert(matches[0] + have, common - have);
        if (match_count == 1 && matches[0][common - 1] != '/') {
            insert(" ", 1);
        } else if (match_count > 1 && common == have) {     /* nothing more in common: show them */
            put("\n", 1);
            for (int i = 0; i < match_count; i++) {
                put_string(matches[i]);
                put("  ", 2);
            }
            put("\n", 1);
        }
    }
    for (int i = 0; i < match_count; i++) free(matches[i]);
    match_count = 0;
    redraw();
}

/* ---- Ctrl+R ----------------------------------------------------------------------------- */

/* The newest history line before number `before` with `query` in it, or -1. */
static int search(int before, const char *query) {
    for (int i = before - 1; i >= 0; i--) if (strstr(history[i], query)) return i;
    return -1;
}

/* True: run the line that was found. */
static bool search_history(void) {
    char query[64] = "", before[96];
    size_t n = 0;
    int found = -1;
    for (;;) {
        const char *match = found >= 0 ? history[found] : "";
        snprintf(before, sizeof(before), "(search) '%s': ", query);
        redraw_with(before, match, strlen(match), 0);
        int key = read_key();
        if (key >= ' ' && key <= '~' && n + 1 < sizeof(query)) {
            query[n++] = (char)key;
            query[n] = '\0';
            found = search(found >= 0 ? found + 1 : history_count, query);
        } else if (key == '\b') {
            if (n > 0) query[--n] = '\0';
            found = n > 0 ? search(history_count, query) : -1;
        } else if (key == CTRL_KEY('R')) {
            int older = found >= 0 ? search(found, query) : -1;
            if (older >= 0) found = older;
        } else {
            /* Enter runs it, Ctrl+C and Esc forget it, others keep it to edit. */
            bool keep = found >= 0 && key != CTRL_KEY('C') && key != 27 && key != K_GONE;
            set_text(keep ? history[found] : "");
            redraw();
            return key == '\n' && keep;
        }
    }
}

/* ---- Reading a line ------------------------------------------------------------------------ */

enum line_result line_edit(const char *the_prompt, char *out, size_t size, line_completer completer) {
    enum line_result result = LINE_OK;
    const char *newline = strrchr(the_prompt, '\n');
    prompt = newline ? newline + 1 : the_prompt;
    if (newline) put(the_prompt, (size_t)(newline + 1 - the_prompt));
    text = out;
    capacity = size - 1;
    length = cursor = 0;
    int browsing = history_count;               /* the history line shown; the count: the new one */
    char *draft = NULL;                         /* what was typed before pressing Up */
    if (!keys_on()) return LINE_END;
    redraw();
    for (bool done = false; !done; ) {
        int key = read_key();
        size_t from = cursor;
        switch (key) {
        case '\n': done = true; continue;
        case K_GONE: result = LINE_END; done = true; continue;
        case CTRL_KEY('C'): result = LINE_CANCELLED; done = true; continue;
        case CTRL_KEY('D'):
            if (length == 0) {
                result = LINE_END;
                done = true;
                continue;
            }
            /* fall through */
        case K_DELETE: if (cursor < length) cut(cursor, utf8_after(text, cursor)); break;
        case '\b': if (cursor > 0) cut(utf8_before(text, cursor), cursor); break;
        case K_LEFT: if (cursor > 0) cursor = utf8_before(text, cursor); break;
        case K_RIGHT: if (cursor < length) cursor = utf8_after(text, cursor); break;
        case K_HOME: case CTRL_KEY('A'): cursor = 0; break;
        case K_END: case CTRL_KEY('E'): cursor = length; break;
        case CTRL_KEY('U'): length = cursor = 0; break;
        case CTRL_KEY('K'): length = cursor; break;
        case CTRL_KEY('W'):
            while (from > 0 && text[from - 1] == ' ') from--;
            while (from > 0 && text[from - 1] != ' ') from--;
            cut(from, cursor);
            break;
        case CTRL_KEY('L'): put_string("\x1b[H\x1b[2J"); break;
        case CTRL_KEY('R'):
            if (search_history()) done = true;
            continue;
        case '\t': complete(completer); continue;
        case K_UP: case K_DOWN: {
            int next = browsing + (key == K_UP ? -1 : 1);
            if (next < 0 || next > history_count) continue;
            if (browsing == history_count) {    /* leaving the new line: keep it */
                text[length] = '\0';
                free(draft);
                draft = strdup(text);
            }
            browsing = next;
            set_text(browsing < history_count ? history[browsing] : draft ? draft : "");
            break;
        }
        default:
            if (key < ' ' || key == 0x7F || key > 0xFF) continue;
            insert_typed(key);
        }
        redraw();
    }
    cursor = length;
    redraw();
    put_string(result == LINE_CANCELLED ? "^C\n" : "\n");
    keys_off();
    free(draft);
    text[result == LINE_OK ? length : 0] = '\0';
    return result;
}
