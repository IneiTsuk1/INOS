/* Web Browser: pages over https and http, with their text, links and pictures.
   `app run browser [ADDRESS]`

   A page is fetched in a thread (fetch.c), read into a list of pieces
   (html.c) and laid out for the window's width (layout.c). Its pictures come
   after it, one at a time. */
#include "libc.h"
#include "fetch.h"
#include "font.h"
#include "html.h"
#include "layout.h"
#include "picture.h"
#include "settings.h"
#include "theme.h"
#include "ui.h"

#define TOP_H   44                      /* the buttons */
#define LOW_H   26
#define PAD     8
#define BAR     12                      /* the scroll bar's room */
#define STEP    48                      /* pixels, for an arrow or a step of the wheel */
#define LOOK_MS 60                      /* how often to look at what is being fetched */
#define MAX_PAGE    (4 << 20)           /* bytes */
#define MAX_PICTURE (8 << 20)
#define MAX_PIXELS  (8 << 20)           /* of all pictures on a page together */
#define MAX_PAST    50
#define CTRL(c) ((c) & 0x1F)

static const char start_page[] =
    "<title>Web Browser</title><h1>Web Browser</h1>"
    "<p>Type an address above, and press Enter. For example:"
    "<ul><li><a href='https://example.com/'>example.com</a>"
    "<li><a href='http://info.cern.ch/'>info.cern.ch</a>, the first web site"
    "<li><a href='https://www.gnu.org/'>gnu.org</a></ul>"
    "<p>This browser shows text, links, and PNG and BMP pictures, from <b>https</b> and <b>http</b> addresses and files. "
    "With https nobody on the way can read or change a page; it is only shown if the server can prove who it is. It does not run programs that are on a page, and it does "
    "not keep or send cookies."
    "<h3>Keys</h3>"
    "<ul><li>Ctrl+L: type an address<li>Alt+Left and Alt+Right, or Backspace: back and forward"
    "<li>Ctrl+R: fetch the page again<li>Esc: stop<li>Ctrl+plus, minus and 0: larger and smaller text</ul>";

static struct ui ui;
static struct ui_widget back = UI_ICON_BUTTON_INIT("back", "Back"), forward = UI_ICON_BUTTON_INIT("forward", "Forward");
static struct ui_widget home = UI_ICON_BUTTON_INIT("place-home", "Start"), again = UI_BUTTON_INIT("Reload");
static struct ui_widget address = UI_TEXTBOX_INIT, status = UI_LABEL_INIT("");
static void draw_page(struct canvas *c, const struct ui_widget *w);
static struct ui_widget view = UI_DRAWING_INIT(draw_page);

static struct page page = { .base = -1 };
static struct layout layout;
static char base[URL_MAX];              /* where the page's links start from */
#define SMALLEST 10                     /* the text */
#define LARGEST  32
static int text_size;

/* Where we have been; `now` is the one that shows, or is on its way. `web`:
   a page on the web sent us there, which may not open files. `guessed`: "https"
   was our idea. */
static struct { char url[URL_MAX]; int top; bool web, guessed; } past[MAX_PAST];
static int past_count, now = -1;

static struct fetch *coming;            /* the page */
static int wanted_top;                  /* scroll there when it is here; -1: to its '#' */
static struct fetch *picture;           /* number `at_picture` of the page */
static int at_picture, pictures_missing;
static size_t pixels;
static char said[300];

/* ---- What shows ------------------------------------------------------------------------------- */

static void draw_page(struct canvas *c, const struct ui_widget *w) {
    const struct theme *th = theme();
    canvas_round(c, 0, 0, w->w, w->h, 8, th->button, 255);
    canvas_round(c, 1, 1, w->w - 2, w->h - 2, 7, th->field, 255);
    struct canvas in = canvas_part(c, 2, 2, w->w - 4, w->h - 4);
    if (in.width) layout_draw(&layout, &page, &in, w->top);
}

static void say(void) {
    if (coming && coming->got) snprintf(said, sizeof(said), "Fetching %.200s: %d KiB", coming->url, (int)(coming->got / 1024));
    else if (coming) snprintf(said, sizeof(said), "Fetching %.200s ...", coming->url);
    else if (picture) snprintf(said, sizeof(said), "Fetching picture %d of %d ...", at_picture + 1, page.picture_count);
    else if (page.full || layout.full) snprintf(said, sizeof(said), "There was not enough memory for all of this page.");
    else if (pictures_missing) snprintf(said, sizeof(said), pictures_missing == 1 ? "%d picture could not be shown" : "%d pictures could not be shown", pictures_missing);
    else said[0] = '\0';
    status.label = said;
    again.label = coming || picture ? "Stop" : "Reload";
    back.disabled = now <= 0;
    forward.disabled = now + 1 >= past_count;
}

static void scroll_to(int top) {
    int last = view.max - view.h;
    view.top = top > last ? last : top;
    if (view.top < 0) view.top = 0;
}

static void lay_out(void) {
    layout_make(&layout, &page, view.w - 4 - BAR, text_size);
    view.max = layout.height + 4;
    scroll_to(view.top);
}

/* The same page again: what is at the top stays there. */
static void lay_out_again(void) {
    struct spot spot = layout_spot(&layout, view.top);
    lay_out();
    if (view.top > 0) scroll_to(layout_find(&layout, spot));
}

static void place(void) {
    int x = PAD;
    ui_place(&back, x, PAD, 32, 28);
    ui_place(&forward, x += 38, PAD, 32, 28);
    ui_place(&home, x += 38, PAD, 32, 28);
    ui_place(&again, x += 38, PAD, 68, 28);
    x += 74;
    ui_place(&address, x, PAD, ui.width - PAD - x, 28);
    ui_place(&view, PAD, TOP_H, ui.width - 2 * PAD, ui.height - TOP_H - LOW_H);
    ui_place(&status, PAD + 4, ui.height - LOW_H + 2, ui.width - 2 * PAD - 8, LOW_H - 4);
    lay_out_again();
}

/* ---- Pictures ------------------------------------------------------------------------------------ */

static void stop_pictures(void) {
    fetch_drop(picture);
    picture = NULL;
    at_picture = page.picture_count;
}

/* Fetch the next one that is missing. The same picture twice is fetched twice. */
static void next_picture(void) {
    char url[URL_MAX];
    struct url from;
    bool web = !url_parse(base, &from) || strcmp(from.scheme, "file") != 0;
    bool secure = web && strcmp(from.scheme, "https") == 0;
    for (; at_picture < page.picture_count && picture == NULL; at_picture += picture == NULL) {
        const struct page_picture *p = &page.pictures[at_picture];
        if (p->picture.pixels) continue;
        if (pixels < MAX_PIXELS && url_join(base, page.words + p->source, url)) {
            /* On a safe page nothing may come that others can change: ask for it safely. */
            struct url to;
            char safe[URL_MAX];
            if (secure && url_parse(url, &to) && strcmp(to.scheme, "http") == 0 && url_with_scheme(url, "https", safe)) strcpy(url, safe);
            picture = fetch_start(url, MAX_PICTURE, FETCH_PART | (web ? FETCH_WEB : 0));
        }
        if (picture == NULL) pictures_missing++;
    }
}

static void picture_here(void) {
    struct canvas new = { 0 };
    bool ok = picture->problem[0] == '\0' && (picture->status == 0 || picture->status == 200) &&
              picture_decode(picture->data, picture->length, &new) == NULL;
    if (ok && (size_t)new.width * (size_t)new.height > MAX_PIXELS - pixels) {
        free(new.pixels);
        ok = false;
    }
    fetch_drop(picture);
    picture = NULL;
    if (ok) {
        pixels += (size_t)new.width * (size_t)new.height;
        page.pictures[at_picture].picture = new;
        lay_out_again();
    } else pictures_missing++;
    at_picture++;
    next_picture();
}

/* ---- Pages -------------------------------------------------------------------------------------------- */

static void to_place(const char *url) {
    const char *name = strchr(url, '#');
    int top = name ? layout_place(&layout, &page, name + 1) : -1;
    if (top >= 0) scroll_to(top);
}

/* Show what was read into `page`. */
static void show(const char *url) {
    char title[64], joined[URL_MAX];
    snprintf(base, sizeof(base), "%s", url);
    if (page.base >= 0 && url_join(url, page.words + page.base, joined)) {
        struct url from, to;                    /* a page on the web cannot say that it is a file */
        if (url_parse(url, &from) && url_parse(joined, &to) && strcmp(from.scheme, to.scheme) == 0) strcpy(base, joined);
    }
    snprintf(title, sizeof(title), "%.60s", page.title[0] ? page.title : "Web Browser");
    window_title(ui.window, title);
    ui_text_set(&address, strcmp(url, "about:start") == 0 ? "" : url);
    pixels = 0;
    at_picture = pictures_missing = 0;
    view.top = 0;
    lay_out();
    if (wanted_top >= 0) scroll_to(wanted_top);
    else to_place(url);
}

/* A page of our own, which says what went wrong. */
static void show_problem(const char *url, const char *problem) {
    char text[URL_MAX + 300];
    int n = snprintf(text, sizeof(text), "This page cannot be shown\n\n%s\n\n%s\n", problem, url);
    page_free(&page);
    page_read_text(&page, text, (size_t)n < sizeof(text) ? (size_t)n : sizeof(text) - 1, false);
    for (int i = 0; i < page.count; i++) page.pieces[i].fixed = false;
    if (page.count) page.pieces[0].bold = true;
    snprintf(page.title, sizeof(page.title), "Not shown");
    show(url);
}

static void page_here(void) {
    struct fetch *f = coming;
    const char *data = (const char *)f->data, *wrong = NULL;
    struct canvas alone = { 0 };
    char problem[300];
    coming = NULL;
    strcpy(past[now].url, f->url);              /* it may have been sent on */
    past[now].web = f->web;
    past[now].guessed = false;                  /* what it was is known now */
    if (f->problem[0]) show_problem(f->url, f->problem);
    else if (strncmp(f->type, "image/", 6) == 0 && (wrong = picture_decode(f->data, f->length, &alone)) != NULL) {
        snprintf(problem, sizeof(problem), "This picture cannot be shown: %s.", wrong);
        show_problem(f->url, problem);
    } else if (!alone.pixels && strncmp(f->type, "text/", 5) != 0 && strcmp(f->type, "application/xhtml+xml") != 0) {
        snprintf(problem, sizeof(problem), "This browser cannot show what is there (%s).", f->type);
        show_problem(f->url, problem);
    } else {
        page_free(&page);
        if (alone.pixels) page_show_picture(&page, alone);
        else if (strstr(f->type, "html")) page_read_html(&page, data, f->length, f->latin);
        else page_read_text(&page, data, f->length, f->latin);
        show(f->url);
        next_picture();
    }
    fetch_drop(f);
}

/* Fetch what is at past[now], and show it from `top` on. */
static void load(int top) {
    const char *url = past[now].url;
    fetch_drop(coming);
    coming = NULL;
    stop_pictures();
    wanted_top = top;
    if (strcmp(url, "about:start") == 0) {
        page_free(&page);
        page_read_html(&page, start_page, sizeof(start_page) - 1, false);
        show(url);
        return;
    }
    ui_text_set(&address, url);
    coming = fetch_start(url, MAX_PAGE, (past[now].web ? FETCH_WEB : 0) | (past[now].guessed ? FETCH_GUESSED : 0));
    if (coming == NULL) show_problem(url, "There is not enough memory for it.");
}

static void leave(void) {
    if (now >= 0) past[now].top = view.top;
}

/* Go to a new address. */
static void go_to(const char *url, bool web, bool guessed) {
    leave();
    if (now + 1 == MAX_PAST) {
        memmove(past, past + 1, sizeof(past) - sizeof(past[0]));
        now--;
    }
    snprintf(past[++now].url, URL_MAX, "%s", url);
    past[now].top = 0;
    past[now].web = web;
    past[now].guessed = guessed;
    past_count = now + 1;
    load(-1);
}

static void go_along(int way) {
    if (now + way < 0 || now + way >= past_count) return;
    leave();
    now += way;
    load(past[now].top);
}

static void stop(void) {
    if (coming) {
        fetch_drop(coming);
        coming = NULL;
        show_problem(past[now].url, "Stopped.");
    }
    stop_pictures();
}

/* Reload is Stop as long as something comes. */
static void reload(void) {
    if (coming || picture) stop();
    else if (now >= 0) load(view.top);
}

static void go_typed(void) {
    char url[URL_MAX];
    bool guessed;
    const char *text = ui_text(&address);
    /* An address too long for the box is only shown in part: Enter there means the whole one. */
    if (now >= 0 && strlen(text) == UI_TEXT_MAX - 1 && strncmp(past[now].url, text, UI_TEXT_MAX - 1) == 0) load(0);
    else if (url_typed(text, url, &guessed)) go_to(url, false, guessed);
    else if (text[0]) {
        snprintf(url, sizeof(url), "%s", text);
        go_to(url, false, false);               /* it will say that this is not an address */
    }
    ui_focus(&ui, &view);
}

static void follow(const char *link) {
    char url[URL_MAX];
    struct url from;
    bool web = !url_parse(base, &from) || (strcmp(from.scheme, "file") != 0 && strcmp(from.scheme, "about") != 0);
    if (!url_join(base, link, url)) {
        go_to(link, web, false);
        return;
    }
    size_t same = strcspn(url, "#");
    if (url[same] == '#' && strncmp(url, base, same) == 0 && (base[same] == '\0' || base[same] == '#')) {
        leave();
        if (now + 1 < MAX_PAST) now++;          /* on this page */
        snprintf(past[now].url, URL_MAX, "%s", url);
        past[now].web = web;
        past_count = now + 1;
        snprintf(base, sizeof(base), "%s", url);
        ui_text_set(&address, url);
        to_place(url);
        return;
    }
    go_to(url, web, false);
}

/* ---- The window ------------------------------------------------------------------------------------------- */

static void set_size(int size) {
    if (size < SMALLEST || size > LARGEST || size == text_size) return;
    text_size = size;
    lay_out_again();
}

/* The user's choice, which stays; or what the theme says again. */
static void choose_size(int size, bool usual) {
    char text[8];
    set_size(size);
    snprintf(text, sizeof(text), "%d", text_size);
    app_setting_set("text_size", usual ? NULL : text);
}

/* False: it closes. */
static bool press_key(int key, int modifiers) {
    bool ctrl = modifiers & INPUT_CTRL, alt = modifiers & INPUT_ALT;
    int screenful = view.h - STEP;
    if (key == CTRL('Q') || key == CTRL('W')) return false;
    if (key == CTRL('L')) {
        ui_focus(&ui, &address);
        ui_text_select(&address, 0, (int)strlen(ui_text(&address)));
    } else if (key == CTRL('R')) reload();
    else if (key == 27) stop();
    else if ((key == KEY_LEFT && alt) || key == '\b') go_along(-1);
    else if (key == KEY_RIGHT && alt) go_along(1);
    else if (ctrl && (key == '+' || key == '=')) choose_size(text_size + 2, false);
    else if (ctrl && key == '-') choose_size(text_size - 2, false);
    else if (ctrl && key == '0') choose_size(theme()->text_size + 2, true);
    else if (key == KEY_DOWN) scroll_to(view.top + STEP);
    else if (key == KEY_UP) scroll_to(view.top - STEP);
    else if (key == KEY_PAGE_DOWN || key == ' ') scroll_to(view.top + screenful);
    else if (key == KEY_PAGE_UP) scroll_to(view.top - screenful);
    else if (key == KEY_HOME) scroll_to(0);
    else if (key == KEY_END) scroll_to(view.max);
    return true;
}

/* True if something came. */
static bool look(void) {
    static size_t got;
    if (coming && fetch_ended(coming)) page_here();
    else if (picture && fetch_ended(picture)) picture_here();
    else if (coming && coming->got / 65536 != got / 65536) got = coming->got;
    else return false;
    return true;
}

int main(int argc, char **argv) {
    char url[URL_MAX], saved[8];
    bool guessed;
    if (ui_open(&ui, "Web Browser", 860, 600, WINDOW_RESIZABLE) < 0) {
        fprintf(stderr, "browser: no desktop\n");
        return 1;
    }
    struct ui_widget *all[] = { &view, &back, &forward, &home, &again, &address, &status };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) ui_add(&ui, all[i]);
    text_size = theme()->text_size + 2;
    if (app_setting_get("text_size", saved, sizeof(saved))) {
        int size = atoi(saved);
        if (size >= SMALLEST && size <= LARGEST) text_size = size;
    }
    place();
    if (argc > 1 && url_typed(argv[1], url, &guessed)) go_to(url, false, guessed);
    else go_to("about:start", false, false);
    ui_focus(&ui, argc > 1 ? &view : &address);
    say();
    ui_draw(&ui);
    for (bool on = true; on; ) {
        struct ui_action a = ui_wait(&ui, coming || picture ? LOOK_MS : 60000);
        bool draw = true;
        if (a.kind == UI_CLOSED) on = false;
        else if (a.kind == UI_RESIZED) place();
        else if (a.kind == UI_CLICKED) {
            int link = a.widget == &view ? layout_link(&layout, &page, a.x - 2, a.y - 2 + view.top) : -1;
            if (a.widget == &back) go_along(-1);
            if (a.widget == &forward) go_along(1);
            if (a.widget == &home) go_to("about:start", false, false);
            if (a.widget == &again) reload();
            ui_focus(&ui, &view);
            if (link >= 0) follow(page.words + page.links[link]);
        } else if (a.kind == UI_ENTERED) go_typed();
        else if (a.kind == UI_PULLED) scroll_to(view.top - a.y);
        else if (a.kind == UI_WHEEL) scroll_to(view.top + a.id * STEP);
        else if (a.kind == UI_KEY) on = press_key(a.key, a.modifiers);
        else draw = false;
        if (look()) draw = true;
        if (!on || !draw) continue;
        say();
        ui_draw(&ui);
    }
    ui_close(&ui);
    return 0;
}
