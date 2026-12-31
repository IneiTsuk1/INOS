/* System Monitor: what the kernel (machine.h) and init say, read again
   each second. */
#pragma once
#include "libc.h"
#include "machine.h"
#include "table.h"

/* The pages, as they stand at the left. */
enum page { PROCESSES, PERFORMANCE, USERS, DETAILS, SERVICES, MESSAGES, PAGES };

extern struct machine machine;              /* main.c */

/* ---- Names (names.c) ---- */
/* What a program is called on the desktop: "Text Editor" for texteditor. NULL: it is
   not one that people start there. */
struct app;
void names_read(void);                      /* again: apps come and go */
const struct app *names_app(const struct task *t);
const char *user_name(unsigned uid);

/* ---- The pages with a table (lists.c) ---- */
/* Fill it with what `page` shows now, but only what has `words` in it. */
void lists_fill(struct table *t, enum page page, const char *words);
/* Its columns, and how it is sorted at first. */
void lists_columns(struct table *t, enum page page);
/* A click on a column's head. */
void lists_sort(struct table *t, enum page page, int column);
/* Open or close the row with this key: a group, or a user. */
void lists_toggle(int64_t key);
/* The program that a row stands for, or NULL. */
const struct task *lists_task(const struct table *t);
/* In the table Messages: who said the chosen one, or -1. */
int lists_speaker(const struct table *t);

/* ---- The page Performance (performance.c) ---- */
void performance_remember(void);            /* after each look at `machine` */
void performance_look(void);                /* what only this page needs, while it shows */
void performance_draw_list(struct canvas *c, const struct ui_widget *w);
void performance_draw(struct canvas *c, const struct ui_widget *w);
int performance_list_height(void);
void performance_click(int y);              /* on the list, `y` from the top of all of it */
bool performance_key(int key);
int performance_chosen_top(void);           /* where the chosen one is in it */
#define PERFORMANCE_CARD_H 64
/* The processors: one graph for all, or one each. */
bool performance_can_split(void), performance_is_split(void);
void performance_split(bool each);

/* ---- What memory is used for (memory.c) ---- */
#define MEMORY_KINDS 8
struct memory {
    unsigned long kb[MEMORY_KINDS];
    int stacks;                         /* the kernel's, */
    unsigned long stack_size, stack_deepest;    /* and how much of one was ever used: bytes */
};
bool look_at_memory(struct memory *m);
/* A bar with all of memory, and under it what each part of it is. */
#define MEMORY_USE_H 118
void draw_memory_use(struct canvas *c, int x, int y, int w, const struct memory *m);
void size_words(char *out, size_t size, unsigned long kb);      /* "12.3 MB" */

/* ---- Services (look.c) ---- */
#define MOST_SERVICES 32
struct service { char name[32], when[16], state[40]; };
int look_at_services(struct service *out, int most);

/* ---- Messages: a warning or an error from the system log (messages.c) ---- */
#define MOST_TROUBLES 100
struct trouble {
    int pid;                            /* who said it; 0: the kernel */
    bool error;
    char text[160], when[12], from[16];
};
/* Read what is new, and how many there are; the newest is number 0. */
int look_at_messages(void);
int messages_found(void);               /* ever, also those that are forgotten */
const struct trouble *trouble(int i);
/* Start the Log Viewer, with only what process `pid` said unless it is 0. */
void open_log(int pid);
