/* See notice.h. */
#include "notice.h"
#include "font.h"
#include "icon.h"
#include "libc.h"
#include "theme.h"

#define ICON   32
#define TEXT_X 52
#define LINE   16

static void age_text(int seconds, char *out, size_t size) {
    if (seconds < 60) snprintf(out, size, "now");
    else if (seconds < 3600) snprintf(out, size, "%d min", seconds / 60);
    else snprintf(out, size, "%d h", seconds / 3600);
}

void notice_draw(struct canvas *on, int x, int y, int width, const struct display_message *notice, bool lit) {
    const struct theme *th = theme();
    const char *text = notice->text + NOTICE_TEXT_AT, *icon = notice->text + NOTICE_ICON_AT;
    int size = th->text_size, room = width - TEXT_X - 10;
    char age[16];
    age_text(notice->x, age, sizeof(age));
    int age_width = font_width(age, size);
    canvas_round(on, x, y, width, NOTICE_H - 6, 10, th->panel_edge, lit ? 60 : 28);
    icon_draw(on, x + 10, y + (NOTICE_H - 6 - ICON) / 2, ICON, icon);
    font_draw_in(on, x + TEXT_X, y + 4, room - age_width - 8, notice->text, th->panel_ink, size);
    font_draw(on, x + width - 10 - age_width, y + 4, age, th->panel_dim, size);
    /* Two lines, broken between words where that is possible. */
    size_t all = strlen(text), n = font_fit(text, all, room, size), word = n;
    if (n < all) while (word > 0 && text[word] != ' ') word--;
    if (word > 0) n = word;
    char first[NOTICE_ICON_AT];
    snprintf(first, sizeof(first), "%.*s", (int)n, text);
    text += n;
    font_draw_in(on, x + TEXT_X, y + 4 + LINE, room, first, th->panel_dim, size);
    font_draw_in(on, x + TEXT_X, y + 4 + 2 * LINE, room, text + strspn(text, " "), th->panel_dim, size);
}
