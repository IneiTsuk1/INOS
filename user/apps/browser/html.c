#include "libc.h"
#include "html.h"
#include "utf8.h"

#define PLAIN     16                    /* the size of plain text */
#define MAX_OPEN  64                    /* elements that change how text looks, inside each other */
#define MAX_NAME  12
#define MAX_VALUE 1024                  /* bytes of an attribute that we keep */
#define MAX_PICTURES 200
#define TAB       8

struct look { unsigned char size, indent; bool bold, fixed, center, pre; int link; };

struct reader {
    struct page *page;
    const char *at, *end;
    struct look now;
    struct { char name[MAX_NAME]; struct look before; } open[MAX_OPEN];
    int depth;
    struct { bool numbered; int next; } lists[8];
    int list;
    bool space;                         /* the last thing was a space or a new line: no other one now */
    bool cell;                          /* this row of a table has had a cell */
    bool latin;
    int column;                         /* in <pre>, for tabs */
    int text_room, piece_room, word_room, link_room, place_room, picture_room;
};

/* ---- The lists of a page ------------------------------------------------------------------- */

/* Room for one more of `size` bytes in *list. False, and the page is full, if there is none. */
static bool more(struct page *page, void *list, int count, int *room, int needed, size_t size) {
    void *old, *new;
    if (page->full) return false;
    if (count + needed <= *room) return true;
    int next = (count + needed) * 2 + 64;
    memcpy(&old, list, sizeof(old));
    new = realloc(old, (size_t)next * size);
    if (new == NULL) {
        page->full = true;
        return false;
    }
    memcpy(list, &new, sizeof(new));
    *room = next;
    return true;
}

static struct piece *add(struct reader *r, enum piece_kind kind) {
    struct page *page = r->page;
    if (!more(page, &page->pieces, page->count, &r->piece_room, 1, sizeof(*page->pieces))) return NULL;
    struct piece *p = &page->pieces[page->count++];
    *p = (struct piece){ .kind = (unsigned char)kind, .size = r->now.size, .indent = r->now.indent, .bold = r->now.bold,
                         .fixed = r->now.fixed, .center = r->now.center, .link = r->now.link, .at = page->length };
    return p;
}

/* Keep an address or a name: where in `words`, or -1. */
static int keep(struct reader *r, const char *word) {
    struct page *page = r->page;
    int length = (int)strlen(word) + 1, at = page->words_length;
    if (!more(page, &page->words, at, &r->word_room, length, 1)) return -1;
    memcpy(page->words + at, word, (size_t)length);
    page->words_length += length;
    return at;
}

/* ---- Text ------------------------------------------------------------------------------------ */

static void put_bytes(struct reader *r, const char *text, int length) {
    struct page *page = r->page;
    struct piece *last = page->count ? &page->pieces[page->count - 1] : NULL;
    if (!more(page, &page->text, page->length, &r->text_room, length, 1)) return;
    if (last == NULL || last->kind != PIECE_TEXT || last->size != r->now.size || last->bold != r->now.bold ||
        last->fixed != r->now.fixed || last->link != r->now.link || last->indent != r->now.indent || last->center != r->now.center) {
        last = add(r, PIECE_TEXT);
        if (last == NULL) return;
    }
    memcpy(page->text + page->length, text, (size_t)length);
    page->length += length;
    last->length += length;
}

static void put_character(struct reader *r, int c) {
    char bytes[4];
    if (c == '\r' || c == 0xAD) return;         /* 0xAD: where a word may be broken */
    if (r->now.pre && c == '\n') {
        add(r, PIECE_BREAK);
        r->column = 0;
        r->space = true;
    } else if (r->now.pre && c == '\t') {
        do put_bytes(r, " ", 1); while (++r->column % TAB != 0);
    } else if (!r->now.pre && (c == ' ' || c == '\n' || c == '\t' || c == '\f')) {
        if (!r->space) put_bytes(r, " ", 1);
        r->space = true;
    } else if (c >= ' ' && c != 127) {
        put_bytes(r, bytes, utf8_put(bytes, c));
        r->space = false;
        r->column++;
    }
}

static void put_text(struct reader *r, const char *text) {
    while (*text) put_character(r, utf8_next(&text));
}

/* The letters 128 to 159 of Windows-1252; the others are as in Unicode. */
static int from_latin(int byte) {
    static const unsigned short high[32] = {
        0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD,
        0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178,
    };
    return byte >= 128 && byte < 160 ? high[byte - 128] : byte;
}

/* "&amp;" and the like at *at: the character, moving *at past it; or 0. */
static int entity(const char **at, const char *end) {
    static const struct { const char *name; int character; } names[] = {
        { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' }, { "nbsp", 0xA0 }, { "copy", 0xA9 },
        { "reg", 0xAE }, { "trade", 0x2122 }, { "hellip", 0x2026 }, { "mdash", 0x2014 }, { "ndash", 0x2013 }, { "lsquo", 0x2018 },
        { "rsquo", 0x2019 }, { "ldquo", 0x201C }, { "rdquo", 0x201D }, { "sbquo", 0x201A }, { "bdquo", 0x201E }, { "laquo", 0xAB },
        { "raquo", 0xBB }, { "lsaquo", 0x2039 }, { "rsaquo", 0x203A }, { "bull", 0x2022 }, { "middot", 0xB7 }, { "sect", 0xA7 },
        { "para", 0xB6 }, { "deg", 0xB0 }, { "plusmn", 0xB1 }, { "times", 0xD7 }, { "divide", 0xF7 }, { "minus", 0x2212 },
        { "frac12", 0xBD }, { "frac14", 0xBC }, { "frac34", 0xBE }, { "sup1", 0xB9 }, { "sup2", 0xB2 }, { "sup3", 0xB3 },
        { "euro", 0x20AC }, { "pound", 0xA3 }, { "yen", 0xA5 }, { "cent", 0xA2 }, { "larr", 0x2190 }, { "uarr", 0x2191 },
        { "rarr", 0x2192 }, { "darr", 0x2193 }, { "harr", 0x2194 }, { "ne", 0x2260 }, { "le", 0x2264 }, { "ge", 0x2265 },
        { "asymp", 0x2248 }, { "infin", 0x221E }, { "iexcl", 0xA1 }, { "iquest", 0xBF }, { "ensp", ' ' }, { "emsp", ' ' },
        { "thinsp", ' ' }, { "shy", 0xAD }, { "dagger", 0x2020 }, { "alpha", 0x3B1 }, { "beta", 0x3B2 }, { "gamma", 0x3B3 },
        { "delta", 0x3B4 }, { "lambda", 0x3BB }, { "mu", 0x3BC }, { "pi", 0x3C0 }, { "sigma", 0x3C3 }, { "omega", 0x3C9 },
        { "Omega", 0x3A9 }, { "Delta", 0x394 }, { "micro", 0xB5 }, { "szlig", 0xDF }, { "aelig", 0xE6 }, { "AElig", 0xC6 },
        { "oslash", 0xF8 }, { "Oslash", 0xD8 }, { "aring", 0xE5 }, { "Aring", 0xC5 }, { "ccedil", 0xE7 }, { "Ccedil", 0xC7 },
        { "ntilde", 0xF1 }, { "Ntilde", 0xD1 }, { "eth", 0xF0 }, { "ETH", 0xD0 }, { "thorn", 0xFE }, { "THORN", 0xDE },
        { "agrave", 0xE0 }, { "aacute", 0xE1 }, { "acirc", 0xE2 }, { "atilde", 0xE3 }, { "auml", 0xE4 }, { "egrave", 0xE8 },
        { "eacute", 0xE9 }, { "ecirc", 0xEA }, { "euml", 0xEB }, { "igrave", 0xEC }, { "iacute", 0xED }, { "icirc", 0xEE },
        { "iuml", 0xEF }, { "ograve", 0xF2 }, { "oacute", 0xF3 }, { "ocirc", 0xF4 }, { "otilde", 0xF5 }, { "ouml", 0xF6 },
        { "ugrave", 0xF9 }, { "uacute", 0xFA }, { "ucirc", 0xFB }, { "uuml", 0xFC }, { "yacute", 0xFD }, { "yuml", 0xFF },
        { "Agrave", 0xC0 }, { "Aacute", 0xC1 }, { "Acirc", 0xC2 }, { "Auml", 0xC4 }, { "Egrave", 0xC8 }, { "Eacute", 0xC9 },
        { "Ecirc", 0xCA }, { "Euml", 0xCB }, { "Icirc", 0xCE }, { "Oacute", 0xD3 }, { "Ocirc", 0xD4 }, { "Ouml", 0xD6 },
        { "Uacute", 0xDA }, { "Ucirc", 0xDB }, { "Uuml", 0xDC },
    };
    const char *s = *at + 1;
    size_t left = (size_t)(end - s);
    int value = 0;
    if (left >= 2 && s[0] == '#') {
        bool hex = s[1] == 'x' || s[1] == 'X';
        const char *digits = s += hex ? 2 : 1;
        for (; s < end && (hex ? isxdigit((unsigned char)*s) : isdigit((unsigned char)*s)); s++) {
            int digit = isdigit((unsigned char)*s) ? *s - '0' : tolower((unsigned char)*s) - 'a' + 10;
            if (value <= 0x10FFFF) value = value * (hex ? 16 : 10) + digit;
        }
        if (s == digits) return 0;
        if (value == 0 || value > 0x10FFFF || (value >= 0xD800 && value < 0xE000)) value = UTF8_BAD;
        value = from_latin(value);
    } else {
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]) && value == 0; i++) {
            size_t n = strlen(names[i].name);
            if (n <= left && memcmp(s, names[i].name, n) == 0 && (n == left || !isalnum((unsigned char)s[n]))) {
                value = names[i].character;
                s += n;
            }
        }
        if (value == 0) return 0;
    }
    if (s < end && *s == ';') s++;
    *at = s;
    return value;
}

/* The next character of the page, at *at. */
static int next_character(const struct reader *r, const char **at, const char *end) {
    if (**at == '&') {
        int c = entity(at, end);
        if (c) return c;
    }
    unsigned char byte = (unsigned char)**at;
    if (byte < 128 || r->latin) {
        (*at)++;
        return from_latin(byte);
    }
    char part[5] = { 0 };                       /* utf8_next wants a '\0', which the page may not have */
    size_t left = (size_t)(end - *at);
    memcpy(part, *at, left < 4 ? left : 4);
    const char *s = part;
    int c = utf8_next(&s);
    *at += s - part;
    return c;
}

/* ---- Tags -------------------------------------------------------------------------------------- */

struct tag { char name[MAX_NAME]; bool closes; const char *at, *end; };        /* at..end: its attributes */

static bool is(const struct tag *t, const char *names) {        /* one of these, with spaces between them */
    size_t n = strlen(t->name);
    for (const char *s = names; *s; ) {
        size_t length = strcspn(s, " ");
        if (length == n && memcmp(s, t->name, n) == 0) return true;
        s += length;
        while (*s == ' ') s++;
    }
    return false;
}

static bool blank(char c) {
    return c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f';
}

/* Read the tag at r->at, which is at its '<', and go past it. False if that
   is no tag, but a '<' in the text. */
static bool read_tag(struct reader *r, struct tag *t) {
    const char *s = r->at + 1, *end = r->end;
    size_t n = 0;
    *t = (struct tag){ 0 };
    if (s < end && (*s == '!' || *s == '?')) {
        if (end - s >= 3 && memcmp(s, "!--", 3) == 0) {
            s += 3;
            while (s < end && !(end - s >= 3 && memcmp(s, "-->", 3) == 0)) s++;
            r->at = end - s >= 3 ? s + 3 : end;
            return true;
        }
        while (s < end && *s != '>') s++;
        r->at = s < end ? s + 1 : end;
        return true;
    }
    if (s < end && *s == '/') {
        t->closes = true;
        s++;
    }
    if (s >= end || !isalpha((unsigned char)*s)) return false;
    for (; s < end && !blank(*s) && *s != '>' && *s != '/'; s++) {
        if (n < MAX_NAME - 1) t->name[n++] = (char)tolower((unsigned char)*s);
    }
    t->at = s;
    for (char quote = 0; s < end && (quote || *s != '>'); s++) {
        if (quote) quote = *s == quote ? 0 : quote;
        else if ((*s == '"' || *s == '\'') && s[-1] == '=') quote = *s;
        else if ((*s == '"' || *s == '\'') && blank(s[-1])) {   /* a = "b" */
            const char *before = s - 1;
            while (before > t->at && blank(*before)) before--;
            if (*before == '=') quote = *s;
        }
    }
    t->end = s;
    r->at = s < end ? s + 1 : end;
    return true;
}

/* The value of an attribute, in UTF-8 and cut to fit. False if the tag does not have it. */
static bool attribute(const struct reader *r, const struct tag *t, const char *name, char *out, size_t size) {
    size_t wanted = strlen(name);
    out[0] = '\0';
    for (const char *s = t->at; s < t->end; ) {
        while (s < t->end && (blank(*s) || *s == '/' || *s == '=')) s++;
        const char *start = s, *value = NULL;
        while (s < t->end && !blank(*s) && *s != '=' && *s != '/') s++;
        size_t length = (size_t)(s - start), n = 0;
        while (s < t->end && blank(*s)) s++;
        const char *stop = s;
        if (s < t->end && *s == '=') {
            s++;
            while (s < t->end && blank(*s)) s++;
            char quote = s < t->end && (*s == '"' || *s == '\'') ? *s++ : 0;
            value = s;
            while (s < t->end && (quote ? *s != quote : !blank(*s))) s++;
            stop = s;
            if (quote && s < t->end) s++;
        }
        if (length != wanted || strncasecmp(start, name, length) != 0) continue;
        while (value && value < stop) {
            char bytes[4];
            int c = next_character(r, &value, stop), count = c ? utf8_put(bytes, c) : 0;
            if (n + (size_t)count >= size) break;
            memcpy(out + n, bytes, (size_t)count);
            n += (size_t)count;
        }
        out[n] = '\0';
        return true;
    }
    return false;
}

static int number_of(const struct reader *r, const struct tag *t, const char *name) {
    char text[16], *end;
    if (!attribute(r, t, name, text, sizeof(text)) || !isdigit((unsigned char)text[0])) return 0;
    long value = strtol(text, &end, 10);
    return *end == '%' || value > 4096 ? 0 : (int)value;
}

/* ---- Elements ------------------------------------------------------------------------------------- */

/* From here until its end tag, text looks as r->now will say. */
static void open_look(struct reader *r, const char *name) {
    if (r->depth == MAX_OPEN) return;           /* it stays so for longer than it should */
    snprintf(r->open[r->depth].name, MAX_NAME, "%s", name);
    r->open[r->depth++].before = r->now;
}

static bool one_of(const char *name, const char *names) {
    struct tag t = { 0 };
    snprintf(t.name, sizeof(t.name), "%s", name);
    return is(&t, names);
}

/* The innermost open one of `names` ends, and all inside it, unless there
   is one of `walls` around those. */
static void close_look(struct reader *r, const char *names, const char *walls) {
    for (int i = r->depth - 1; i >= 0; i--) {
        if (one_of(r->open[i].name, names)) {
            r->now = r->open[i].before;
            r->depth = i;
            return;
        }
        if (one_of(r->open[i].name, walls)) return;
    }
}

/* Text after this starts on a new line, with at least this much free above it. */
static void block(struct reader *r, int gap) {
    struct page *page = r->page;
    struct piece *last = page->count ? &page->pieces[page->count - 1] : NULL;
    r->space = true;
    r->column = 0;
    if (last && last->kind == PIECE_BLOCK) {
        if (last->gap < gap) last->gap = (unsigned char)gap;
        return;
    }
    if ((last = add(r, PIECE_BLOCK)) != NULL) last->gap = (unsigned char)gap;
}

/* Go past the text up to `</name>`, or to the end. */
static void skip_to_end(struct reader *r, const char *name) {
    size_t n = strlen(name);
    for (const char *s = r->at; ; s++) {
        while (s < r->end && *s != '<') s++;
        if (s == r->end) {
            r->at = r->end;
            return;
        }
        if ((size_t)(r->end - s) > n + 1 && s[1] == '/' && strncasecmp(s + 2, name, n) == 0) {
            r->at = s;
            return;
        }
    }
}

static void read_title(struct reader *r) {
    const char *s = r->at;
    size_t n = 0;
    bool space = true;
    skip_to_end(r, "title");
    while (s < r->at) {
        char bytes[4];
        int c = next_character(r, &s, r->at);
        if (c < ' ') c = ' ';
        if (c == ' ' && space) continue;
        space = c == ' ';
        int count = utf8_put(bytes, c);
        if (n + (size_t)count >= sizeof(r->page->title)) break;
        memcpy(r->page->title + n, bytes, (size_t)count);
        n += (size_t)count;
    }
    while (n > 0 && r->page->title[n - 1] == ' ') n--;
    r->page->title[n] = '\0';
}

/* Is `part`, in small letters, somewhere in `text`? */
static bool has(const char *text, const char *part) {
    for (size_t n = strlen(part); *text; text++) if (strncasecmp(text, part, n) == 0) return true;
    return false;
}

/* <meta charset=X>, or <meta http-equiv=Content-Type content="text/html; charset=X">. */
static void read_meta(struct reader *r, const struct tag *t) {
    char value[128];
    if (!attribute(r, t, "charset", value, sizeof(value))) {
        char kind[32];
        if (!attribute(r, t, "http-equiv", kind, sizeof(kind)) || strcasecmp(kind, "content-type") != 0) return;
        if (!attribute(r, t, "content", value, sizeof(value))) return;
    }
    if (has(value, "utf-8") || has(value, "utf8")) r->latin = false;
    if (has(value, "8859-1") || has(value, "1252") || has(value, "ascii")) r->latin = true;
}

static void add_picture(struct reader *r, const struct tag *t) {
    struct page *page = r->page;
    char address[MAX_VALUE], says[256];
    int width = number_of(r, t, "width"), height = number_of(r, t, "height");
    bool found = attribute(r, t, "src", address, sizeof(address)) && address[0];
    attribute(r, t, "alt", says, sizeof(says));
    if (width == 1 || height == 1) return;      /* only there to count who reads it */
    if (!found || page->picture_count >= MAX_PICTURES) {
        put_text(r, says);
        return;
    }
    if (!more(page, &page->pictures, page->picture_count, &r->picture_room, 1, sizeof(*page->pictures))) return;
    int source = keep(r, address), text = keep(r, says);
    struct piece *p = source < 0 || text < 0 ? NULL : add(r, PIECE_PICTURE);
    if (p == NULL) return;
    p->which = page->picture_count;
    page->pictures[page->picture_count++] = (struct page_picture){ .source = source, .says = text, .width = width, .height = height };
    r->space = false;
}

static void add_place(struct reader *r, const struct tag *t) {
    struct page *page = r->page;
    char name[128];
    if (!attribute(r, t, "id", name, sizeof(name)) && !(is(t, "a") && attribute(r, t, "name", name, sizeof(name)))) return;
    if (!name[0] || !more(page, &page->places, page->place_count, &r->place_room, 1, sizeof(*page->places))) return;
    int at = keep(r, name);
    struct piece *p = at < 0 ? NULL : add(r, PIECE_PLACE);
    if (p == NULL) return;
    p->which = page->place_count;
    page->places[page->place_count++] = at;
}

static void open_link(struct reader *r, const struct tag *t) {
    struct page *page = r->page;
    char address[MAX_VALUE];
    close_look(r, "a", "table");
    if (!attribute(r, t, "href", address, sizeof(address))) return;
    if (!more(page, &page->links, page->link_count, &r->link_room, 1, sizeof(*page->links))) return;
    int at = keep(r, address);
    if (at < 0) return;
    open_look(r, "a");
    r->now.link = page->link_count;
    page->links[page->link_count++] = at;
}

static void open_item(struct reader *r) {
    char mark[16];
    int list = r->list > 8 ? 8 : r->list;
    block(r, 0);
    if (list > 0 && r->lists[list - 1].numbered) snprintf(mark, sizeof(mark), "%d. ", r->lists[list - 1].next++);
    else snprintf(mark, sizeof(mark), "• ");
    put_text(r, mark);
    r->space = true;
}

static void open_list(struct reader *r, const struct tag *t) {
    block(r, r->list ? 0 : 10);
    open_look(r, t->name);
    if (r->now.indent < 12) r->now.indent++;
    if (is(t, "dl")) return;
    int start = number_of(r, t, "start");
    if (r->list < 8) {
        r->lists[r->list].numbered = is(t, "ol");
        r->lists[r->list].next = start ? start : 1;
    }
    r->list++;
}

#define BLOCKS "p div section article header footer main nav aside form fieldset figure figcaption address center blockquote " \
               "pre ul ol dl li dt dd table tr caption h1 h2 h3 h4 h5 h6 hr details summary body legend"

static void close_tag(struct reader *r, const struct tag *t) {
    bool look = is(t, "p div center blockquote pre ul ol dl td th caption h1 h2 h3 h4 h5 h6 b strong a code tt kbd samp small big dt");
    bool was_open = false;
    for (int i = 0; i < r->depth; i++) was_open |= strcmp(r->open[i].name, t->name) == 0;
    if (is(t, "ul ol") && was_open && r->list > 0) r->list--;
    if (is(t, BLOCKS)) {
        if (is(t, "table")) r->cell = false;
        if (is(t, "table")) close_look(r, "td th caption", "table");
        block(r, is(t, "p pre blockquote h1 h2 h3 h4 h5 h6 table") ? 10 : is(t, "ul ol dl") && r->list == 0 ? 10 : 0);
    }
    if (look || is(t, "table")) close_look(r, t->name, is(t, "table td th caption") ? "" : "table");
}

static void open_tag(struct reader *r, const struct tag *t) {
    char value[32];
    if (is(t, "script style textarea select svg iframe object template noframes audio video canvas")) {
        if (!(t->end > t->at && t->end[-1] == '/')) skip_to_end(r, t->name);
        return;
    }
    if (is(t, "title")) {
        read_title(r);
        return;
    }
    if (is(t, "meta")) read_meta(r, t);
    if (is(t, "base") && r->page->base < 0) {
        char address[MAX_VALUE];
        if (attribute(r, t, "href", address, sizeof(address))) r->page->base = keep(r, address);
    }
    if (is(t, "td th tr caption")) close_look(r, "td th caption", "table");
    if (is(t, BLOCKS)) {
        if (!is(t, "tr caption")) close_look(r, "p", "table td th div center blockquote");
        if (is(t, "h1 h2 h3 h4 h5 h6")) close_look(r, "h1 h2 h3 h4 h5 h6", "table div");
        if (is(t, "dt dd")) close_look(r, "dt", "dl table");
        if (!is(t, "li ul ol dl")) block(r, is(t, "p pre blockquote table") ? 10 : is(t, "h1 h2 h3 h4 h5 h6") ? 14 : 0);
    }
    bool centered = attribute(r, t, "align", value, sizeof(value)) && strcasecmp(value, "center") == 0;
    bool aligned = value[0] != '\0';
    add_place(r, t);
    if (is(t, "br")) {
        add(r, PIECE_BREAK);
        r->space = true;
        r->column = 0;
    } else if (is(t, "hr")) {
        add(r, PIECE_RULE);
        block(r, 0);
    } else if (is(t, "a")) open_link(r, t);
    else if (is(t, "img")) add_picture(r, t);
    else if (is(t, "ul ol dl menu")) open_list(r, t);
    else if (is(t, "li")) open_item(r);
    else if (is(t, "tr")) r->cell = false;
    else if (is(t, "b strong")) {
        open_look(r, t->name);
        r->now.bold = true;
    } else if (is(t, "code tt kbd samp")) {
        open_look(r, t->name);
        r->now.fixed = true;
    } else if (is(t, "small big")) {
        open_look(r, t->name);
        r->now.size = is(t, "small") ? 14 : 19;
    } else if (is(t, "h1 h2 h3 h4 h5 h6")) {
        static const unsigned char sizes[] = { 32, 25, 20, 17, 16, 15 };
        open_look(r, t->name);
        r->now.size = sizes[t->name[1] - '1'];
        r->now.bold = true;
        if (aligned) r->now.center = centered;
    } else if (is(t, "pre")) {
        open_look(r, t->name);
        r->now.pre = r->now.fixed = true;
        if (r->at < r->end && *r->at == '\r') r->at++;
        if (r->at < r->end && *r->at == '\n') r->at++;
    } else if (is(t, "blockquote dd")) {
        if (is(t, "blockquote")) open_look(r, t->name);
        if (is(t, "blockquote") && r->now.indent < 12) r->now.indent++;
    } else if (is(t, "dt")) {
        open_look(r, t->name);
        r->now.bold = true;
    } else if (is(t, "center p div table caption")) {
        open_look(r, t->name);
        if (is(t, "center caption")) r->now.center = true;
        else if (is(t, "table")) r->now.center = r->now.center || centered;
        else if (aligned) r->now.center = centered;
    } else if (is(t, "td th")) {
        if (r->cell) {
            add(r, PIECE_GAP);
            r->space = true;
        }
        r->cell = true;
        open_look(r, t->name);
        if (is(t, "th")) r->now.bold = true;
    }
}

static struct reader start(struct page *page, bool latin) {
    *page = (struct page){ .base = -1 };
    return (struct reader){ .page = page, .now = { .size = PLAIN, .link = -1 }, .space = true, .latin = latin };
}

void page_read_html(struct page *page, const char *html, size_t length, bool latin) {
    struct reader r = start(page, latin);
    struct tag t;
    r.at = html;
    r.end = html + length;
    if (length >= 3 && memcmp(html, "\xEF\xBB\xBF", 3) == 0) {
        r.at += 3;
        r.latin = false;
    }
    while (r.at < r.end && !page->full) {
        if (*r.at == '<' && read_tag(&r, &t)) {
            if (t.name[0] && t.closes) close_tag(&r, &t);
            else if (t.name[0]) open_tag(&r, &t);
        } else put_character(&r, next_character(&r, &r.at, r.end));
    }
}

void page_read_text(struct page *page, const char *text, size_t length, bool latin) {
    struct reader r = start(page, latin);
    const char *end = text + length;
    r.now.pre = r.now.fixed = true;
    while (text < end && !page->full) {
        if (*text == '&') {                     /* here it is only that */
            put_character(&r, '&');
            text++;
        } else put_character(&r, next_character(&r, &text, end));
    }
}

void page_show_picture(struct page *page, struct canvas picture) {
    struct reader r = start(page, false);
    page->pictures = calloc(1, sizeof(*page->pictures));
    int empty = page->pictures ? keep(&r, "") : -1;
    struct piece *p = empty < 0 ? NULL : add(&r, PIECE_PICTURE);
    if (p == NULL) {
        free(picture.pixels);
        page->full = true;
        return;
    }
    page->pictures[0] = (struct page_picture){ .source = empty, .says = empty, .picture = picture };
    page->picture_count = 1;
}

void page_free(struct page *page) {
    for (int i = 0; i < page->picture_count; i++) {
        free(page->pictures[i].picture.pixels);
        free(page->pictures[i].shown.pixels);
    }
    free(page->text);
    free(page->pieces);
    free(page->words);
    free(page->links);
    free(page->places);
    free(page->pictures);
    *page = (struct page){ .base = -1 };
}
