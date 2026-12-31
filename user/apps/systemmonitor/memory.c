/* System Monitor: what all of RAM is used for, as the
   kernel counts it (/proc/memory, docs/memory.md). */
#include "monitor.h"
#include "canvas.h"
#include "font.h"
#include "theme.h"

/* What it shows, each made of one or more of the kernel's owners. */
static const struct {
    const char *title, *owners;             /* the owners between spaces */
    uint32_t colour;
} kinds[MEMORY_KINDS] = {
    { "Programs",      " programs ",                         RGB(136, 118, 217) },
    { "Shared memory", " shared ",                           RGB(178, 160, 236) },
    { "Screen",        " graphics ",                         RGB(71, 139, 222) },
    { "Kernel data",   " heap ",                             RGB(64, 168, 190) },
    { "Page tables",   " tables ",                           RGB(113, 214, 189) },
    { "Kernel stacks", " stacks ",                           RGB(224, 156, 52) },
    { "Kernel itself", " reserved kernel devices modules ",  RGB(143, 163, 194) },
    { "Files kept",    " files ",                            RGB(200, 212, 232) },   /* there is always room for something else */
};

void size_words(char *out, size_t size, unsigned long kb) {
    if (kb < 1000) snprintf(out, size, "%lu KB", kb);
    else if (kb < 100000) snprintf(out, size, "%.1f MB", (double)kb / 1024);
    else if (kb < 10000000) snprintf(out, size, "%lu MB", kb / 1024);
    else snprintf(out, size, "%.1f GB", (double)kb / (1024 * 1024));
}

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

void draw_memory_use(struct canvas *c, int x, int y, int w, const struct memory *m) {
    const struct theme *th = theme();
    int size = th->text_size, left = x + 1, wide = (w - 16) / 2;
    font_draw_in(c, x, y, w, "Memory composition", th->dim, size - 1);
    y += 18;
    canvas_fill(c, x, y, w, 24, kinds[0].colour);
    canvas_fill(c, x + 1, y + 1, w - 2, 22, th->card);
    for (int i = 0; i < MEMORY_KINDS && machine.memory_kb; i++) {
        int part = (int)((uint64_t)(w - 2) * m->kb[i] / machine.memory_kb);
        if (part < 2 && m->kb[i]) part = 2;
        if (left + part > x + w - 1) part = x + w - 1 - left;
        if (part <= 0) continue;
        canvas_fill(c, left, y + 1, part, 22, kinds[i].colour);
        canvas_fill(c, left + part - 1, y + 1, 1, 22, th->card);
        left += part;
    }
    y += 31;
    for (int i = 0; i < MEMORY_KINDS; i++) {
        char words[24];
        int at = x + i / (MEMORY_KINDS / 2) * (wide + 16), row = y + i % (MEMORY_KINDS / 2) * 17;
        size_words(words, sizeof(words), m->kb[i]);
        canvas_round(c, at, row + 4, 9, 9, 3, kinds[i].colour, 255);
        font_draw_in(c, at + 16, row, wide - 90, kinds[i].title, th->dim, size - 1);
        font_draw(c, at + wide - font_width(words, size - 1), row, words, th->ink, size - 1);
    }
}
