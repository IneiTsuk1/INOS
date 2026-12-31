/* The pages of Settings. main.c has the window: the sections at the left, the search,
   and the title of the page that shows. A page is a stack of cards, which its `show`
   puts under one another with the functions below. */
#pragma once
#include "ui.h"

/* In the order of the sections at the left; then the pages that a section leads to. */
enum page_id {
    PAGE_SYSTEM, PAGE_NETWORK, PAGE_LOOK, PAGE_APPS, PAGE_ACCOUNTS, PAGE_ACCESS, SECTIONS,
    PAGE_SOUND = SECTIONS, PAGE_NOTICES, PAGE_STORAGE, PAGE_ABOUT, PAGE_COLOURS, PAGE_BACKGROUND, PAGE_DEFAULTS, PAGES
};

struct page {
    void (*add)(void);                          /* once: ui_add for its widgets */
    void (*show)(void);                         /* look at everything again, and place it */
    void (*act)(const struct ui_action *a);     /* what ui_wait said, while it shows */
    void (*leave)(void);                        /* another page comes, or the end; or NULL */
};
extern const struct page look_page, colours_page, background_page, access_page;     /* look.c */
extern const struct page system_page, sound_page, notices_page, storage_page, about_page, network_page, apps_page;  /* system.c */
extern const struct page defaults_page, accounts_page;                              /* defaults.c, people.c */

extern struct ui ui;

/* Go to a page, or show this one again: something on it changed. */
void page_open(enum page_id page);
void page_again(void);
/* If nothing else happens, `act` gets UI_NOTHING after this many milliseconds. */
void page_soon(int ms);

/* ui_add for all of these, from the page's `add`. */
void page_add(struct ui_widget *const *all, size_t count);
#define ADD(...) do { struct ui_widget *const all[] = { __VA_ARGS__ }; page_add(all, sizeof(all) / sizeof(all[0])); } while (0)

/* The next card, and what is on it at the right, w x h pixels (or NULL). */
void page_card(struct ui_widget *card, struct ui_widget *control, int w, int h);
/* One more on the last card, to the left of what is there. */
void page_control(struct ui_widget *control, int w, int h);
/* Something as wide as the page, h pixels high; 0: all the room above `below` more pixels. */
void page_wide(struct ui_widget *w, int h, int below);
/* Buttons in a row at the right, from left to right. */
void page_buttons(struct ui_widget *const *buttons, const int *widths, int count);

/* Save a setting and tell everybody (settings.h). */
void page_save(const char *file, const char *name, const char *value);
/* Start one of the apps in /apps. */
void page_start(const char *app);
