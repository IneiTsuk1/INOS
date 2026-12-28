/* System Monitor's page about memory: what all of RAM is used for, as the
   kernel counts it (/proc/memory, docs/memory.md). */
#include "monitor.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"

/* What the page shows, each made of one or more of the kernel's owners. */
static const struct {
    const char *title, *about, *owners;     /* the owners between spaces */
} kinds[MEMORY_KINDS] = {
    { "Programs",      "their data, and what they changed",  " programs " },
    { "Files",         "read before, and kept while there is room", " files " },
    { "Shared memory", "windows, and what programs share",   " shared " },
    { "Screen",        "the picture that is shown",          " graphics " },
    { "Kernel data",   "what the kernel keeps track of",     " heap " },
    { "Page tables",   "where each program's memory is",     " tables " },
    { "Kernel stacks", "one for each thread, and some more", " stacks " },
    { "Kernel itself", "its code, drivers and the firmware", " reserved kernel devices modules " },
};

bool look_at_memory(struct memory *m) {
    char line[80], name[32], word[36];
    unsigned long value;
    FILE *f = fopen("/proc/memory", "re");
    if (f == NULL) return false;
    *m = (struct memory){ 0 };
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%31s %lu", name, &value) != 2) continue;
        if (strcmp(name, "stack-count") == 0) m->stacks = (int)value;
        if (strcmp(name, "stack-size") == 0) m->stack_size = value;
        if (strcmp(name, "stack-deepest") == 0) m->stack_deepest = value;
        snprintf(word, sizeof(word), " %s ", name);
        for (int i = 0; i < MEMORY_KINDS; i++) if (strstr(kinds[i].owners, word)) m->kb[i] += value;
    }
    fclose(f);
    return true;
}

/* A line for each kind, with a bar: how much, next to the biggest. */
void draw_memory_page(struct canvas *c, const struct memory *m) {
    const struct theme *th = theme();
    int size = th->text_size, line = (c->height - 12) / MEMORY_KINDS, bar = c->width / 2, room = c->width - bar - 96;
    unsigned long most = 1;
    for (int i = 0; i < MEMORY_KINDS; i++) if (m->kb[i] > most) most = m->kb[i];
    canvas_round(c, 0, 0, c->width, c->height, 8, th->button, 255);
    canvas_round(c, 1, 1, c->width - 2, c->height - 2, 7, th->field, 255);
    for (int i = 0; i < MEMORY_KINDS; i++) {
        char words[24];
        int y = 6 + i * line, middle = y + line / 2, wide = (int)((unsigned long)room * m->kb[i] / most);
        font_draw_in(c, 14, middle - size - 3, bar - 24, kinds[i].title, th->ink, size);
        font_draw_in(c, 14, middle + 1, bar - 24, kinds[i].about, th->dim, size - 2);
        canvas_fill_alpha(c, bar, middle - 6, 1, 12, th->edge, 255);
        if (m->kb[i] > 0) canvas_round(c, bar + 1, middle - 5, wide < 3 ? 3 : wide, 10, wide < 8 ? 1 : 4, th->accent, 255);
        size_words(words, sizeof(words), m->kb[i]);
        font_draw(c, c->width - 14 - font_width(words, size), middle - size / 2 - 2, words, th->ink, size);
    }
}
