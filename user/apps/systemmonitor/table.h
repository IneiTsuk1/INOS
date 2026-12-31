/* A table for System Monitor: columns with heads that sort it, groups that open and
   close, and cells that are tinted by how much they say (table.c). It is two drawings
   (ui.h): the heads, and under them the rows, which scroll. */
#pragma once
#include "ui.h"

#define TABLE_COLUMNS  8
#define TABLE_ROWS     320
#define TABLE_ROW_H    28
#define TABLE_HEAD_H   30
#define TABLE_TOTALS_H 50                   /* the heads, with `total` above them */

struct table_column {
    const char *title;
    int width;                              /* the first one takes what is left */
    bool number;                            /* it is written at the right, */
    bool heat;                              /*   and tinted */
    char total[12];                         /* of all rows, in large; or "" */
};

struct table_row {
    int64_t key;                            /* which one it is, wherever it stands */
    const char *icon, *name;                /* icon: or NULL */
    char cell[TABLE_COLUMNS - 1][40];       /* the columns after the first */
    float heat[TABLE_COLUMNS - 1];          /* 0 to 1 */
    int depth;                              /* how far to the right it begins */
    bool opens, open;                       /* it has rows under it, and they show */
    bool group;                             /* a title among the rows */
};

struct table {
    struct table_column columns[TABLE_COLUMNS];
    int column_count;
    struct table_row rows[TABLE_ROWS];
    int count;
    int64_t chosen;                         /* its key; TABLE_NONE */
    int sorted;                             /* the column that it is in the order of, or -1: it has its own */
    bool down;                              /* the largest first */
    bool flat;                              /* no row opens: the names need no room for an arrow */
    const char *empty;                      /* what to say when there is no row */
};
#define TABLE_NONE INT64_MIN

/* The next row, empty; the last one again if there are too many. */
struct table_row *table_add(struct table *t);
const struct table_row *table_chosen(const struct table *t);

/* What the widgets draw. `focused`: it has the keys. */
void table_draw_heads(struct canvas *c, const struct table *t);
void table_draw_rows(struct canvas *c, const struct ui_widget *w, const struct table *t, bool focused);

/* After the rows changed: they still have a scroll bar if they need one. */
void table_fit(struct ui_widget *w, const struct table *t);
void table_scroll(struct ui_widget *w, int pixels);
/* What is at this place in the widgets, or -1. */
int table_column_at(const struct ui_widget *heads, const struct table *t, int x);
int table_row_at(const struct ui_widget *w, const struct table *t, int y);
/* Choose a row, and scroll to it. */
void table_choose(struct ui_widget *w, struct table *t, int row);
/* A key that moves the choice. False if it does not. */
bool table_key(struct ui_widget *w, struct table *t, int key, int modifiers);
