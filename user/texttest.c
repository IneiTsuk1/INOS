/* texttest: checks UTF-8 (utf8.h), the smooth font (font.h), also with
   damaged font files, and the desktop's theme. A line per check, and
   "texttest: ok" if all passed. It needs no desktop. */
#include "libc.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"
#include "utf8.h"
#include "sys/mman.h"

#define W 300
#define H 40
#define PAPER 0xFFFFFF

static int failures;

static void check(const char *what, bool ok) {
    printf("texttest: %s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok) failures++;
}

static bool reads_as(const char *s, const int *want, int count) {
    for (int i = 0; i < count; i++) if (utf8_next(&s) != want[i]) return false;
    return utf8_next(&s) == 0;
}

static void test_utf8(void) {
    bool ok = true;
    for (int c = 1; c <= 0x10FFFF; c++) {
        char s[5] = { 0 };
        const char *p = s;
        int n = utf8_put(s, c), want = c >= 0xD800 && c < 0xE000 ? UTF8_BAD : c;
        if (utf8_next(&p) != want || p != s + n || utf8_before(s, (size_t)n) != 0) ok = false;
    }
    check("every character is written and read back", ok);
    check("an overlong '/' is not a '/'", reads_as("\xC0\xAF", (int[]){ UTF8_BAD, UTF8_BAD }, 2));
    check("a surrogate is not a character", reads_as("\xED\xA0\x80", (int[]){ UTF8_BAD }, 1));
    check("a character cut short does not eat the next", reads_as("\xE2\x82x", (int[]){ UTF8_BAD, 'x' }, 2));
    const char *text = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80";          /* a é € and a face */
    check("a cursor moves by whole characters", utf8_after(text, 1) == 3 && utf8_after(text, 3) == 6 &&
          utf8_before(text, 10) == 6 && utf8_before(text, 6) == 3 && utf8_before(text, 1) == 0 &&
          utf8_count(text, strlen(text)) == 4);
}

static uint32_t pixels[W * H];
static struct canvas canvas = { pixels, W, H, W };

/* Draw it, black on white. How many pixels are black, and how many grey. */
static int black, grey;
static void draw(const char *text, int size) {
    canvas_fill(&canvas, 0, 0, W, H, PAPER);
    font_draw(&canvas, 4, 4, text, 0, size);
    black = grey = 0;
    for (int i = 0; i < W * H; i++) {
        if (pixels[i] == 0) black++;
        else if (pixels[i] != PAPER) grey++;
    }
}

static void test_font(void) {
    draw("Hello", 13);
    check("text has soft edges", black > 0 && grey > 20);
    draw("l", 24);
    int thin = black + grey;
    draw("\xE2\x96\x88", 24);                      /* a full block */
    check("a full block is full", black > 10 * thin / 4 && black > 4 * grey);
    check("letters are as wide as they look", font_width("iiii", 13) < font_width("mmmm", 13));
    check("twice the size, twice the width", abs(font_width("Settings", 26) - 2 * font_width("Settings", 13)) <= 2);
    check("AV sits closer than A and V", font_width("AVAVAV", 40) < 3 * (font_width("A", 40) + font_width("V", 40)) - 6);
    draw("e", 24);
    int e = black + grey;
    draw("\xC3\xA9", 24);
    check("\xC3\xA9 is an e with an accent", black + grey > e && font_width("\xC3\xA9", 24) == font_width("e", 24));
    const char *text = "Gr\xC3\xBC\xC3\x9F" "e";
    bool ok = true;
    for (size_t n = 0; text[n]; n = utf8_after(text, n)) {
        if (font_position(text, font_width_of(text, n, 13), 13) != n) ok = false;
    }
    check("a click finds the character it is on", ok && font_position(text, 1000, 13) == strlen(text) &&
          font_position(text, -5, 13) == 0);
    canvas_fill(&canvas, 0, 0, W, H, PAPER);
    font_draw_in(&canvas, 4, 4, 60, "Too long for sixty pixels", 0, 13);
    ok = true;
    for (int y = 0; y < H; y++) for (int x = 65; x < W; x++) if (pixels[y * W + x] != PAPER) ok = false;
    check("text that does not fit is cut", ok);
    canvas_fill(&canvas, 0, 0, W, H, PAPER);
    struct canvas part = canvas_part(&canvas, 100, 10, 50, 15);
    font_draw(&part, -50, -30, "off every edge of the canvas, and much too long for it as well", 0, 60);
    ok = true;
    bool any = false;
    for (int i = 0; i < W * H; i++) {
        bool inside = i % W >= 100 && i % W < 150 && i / W >= 10 && i / W < 25;
        if (pixels[i] == PAPER) continue;
        if (inside) any = true;
        else ok = false;
    }
    check("nothing is drawn outside a canvas", ok && any);
}

static bool same_picture(const uint32_t *want) {
    return memcmp(pixels, want, sizeof(pixels)) == 0;
}

static void test_damaged(void) {
    int fd = open(FONT_FILE, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) {
        check("the font is on the disk", false);
        return;
    }
    size_t size = (size_t)st.st_size;
    const uint8_t *file = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    uint8_t *copy = malloc(size);
    static uint32_t before[W * H];
    draw("Hello", 13);
    memcpy(before, pixels, sizeof(before));
    srand(1);
    int opened = 0;
    for (int i = 0; i < 60; i++) {
        memcpy(copy, file, size);
        for (int hits = 200; hits > 0; hits--) {        /* half of the time the headers too */
            size_t at = i % 2 && hits <= 3 ? (size_t)rand() % 400 : 400 + (size_t)rand() % (size - 400);
            copy[at] = (uint8_t)rand();
        }
        if (font_use(copy, i % 5 ? size : (size_t)rand() % size)) opened++;
        draw("Hello \xC3\xA9 \xE2\x82\xAC \xD0\x96 AVA", 20);
    }
    printf("texttest: %d of 60 damaged fonts could still be opened\n", opened);
    check("damaged font files do no harm", opened > 0);
    check("a file that is no font is refused", !font_use((const uint8_t *)"not a font at all", 17));
    draw("Hello", 13);
    check("without a font, text is still drawn", black > 0 && grey == 0 && font_width("Hello", 13) == 40);
    check("and the real one comes back", font_use(NULL, 0));
    draw("Hello", 13);
    check("and draws as before", same_picture(before));
    free(copy);
    munmap((void *)file, size);
    close(fd);
}

static void test_fixed(void) {
    static uint32_t question[16 * 16];
    struct canvas c = { pixels, 16, 16, 16 };
    canvas_glyph(&c, 0, 0, '?', 0, PAPER);
    memcpy(question, pixels, sizeof(question));
    canvas_glyph(&c, 0, 0, 0x2500, 0, PAPER);           /* a line, for boxes */
    check("the terminal's font has more than ASCII", memcmp(question, pixels, sizeof(question)) != 0);
    canvas_glyph(&c, 0, 0, 0x6F22, 0, PAPER);
    check("and ? for what it does not have", memcmp(question, pixels, sizeof(question)) == 0);
}

/* What a program with this .theme in its home directory gets. */
static bool themed(const char *settings, uint32_t accent, uint32_t face, int text_size) {
    FILE *f = fopen("/tmp/.theme", "w");
    if (f == NULL) return false;
    fputs(settings, f);
    fclose(f);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        setenv("HOME", "/tmp", 1);
        if (freopen("/dev/null", "w", stderr) == NULL) _exit(2);        /* what it says of bad lines */
        const struct theme *t = theme();
        _exit(t->accent == accent && t->face == face && t->text_size == text_size ? 0 : 1);
    }
    int status = 1;
    waitpid(pid, &status, 0);
    unlink("/tmp/.theme");
    return status == 0;
}

static void test_theme(void) {
    check("a theme's colours and size", themed("# mine\naccent = #16a34a\n\ntext_size=14\n", 0x16A34A, 0xF1F5F9, 14));
    check("the dark one", themed("base = dark\n", 0x2563EB, 0x1E293B, 13));
    check("mistakes in it are passed over", themed("accent = red\naccent = #12\ntext_size = 900\nwhat\n = \nnope = #000000\n",
                                                   0x2563EB, 0xF1F5F9, 13));
}

int main(void) {
    test_utf8();
    test_font();
    test_damaged();
    test_fixed();
    test_theme();
    printf("texttest: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
