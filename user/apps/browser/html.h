/* What a page says, as a list of pieces in the order they are read: text
   with how it looks, line ends, pictures and links. The program never runs
   what is on a page, and leaves out what it does not know. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "canvas.h"

enum piece_kind {
    PIECE_TEXT,
    PIECE_BREAK,                        /* the line ends here */
    PIECE_BLOCK,                        /* and `gap` is free below it, in 16ths of the text's size */
    PIECE_RULE,                         /* a line across the page */
    PIECE_GAP,                          /* to the next cell of a table */
    PIECE_PICTURE,                      /* number `which` */
    PIECE_PLACE,                        /* a link can go here: name number `which` */
};

struct piece {
    unsigned char kind, gap;
    unsigned char size;                 /* of the text, in 16ths of the plain one */
    unsigned char indent;               /* how many steps from the left */
    bool bold, fixed, center;           /* fixed: every letter as wide */
    int link;                           /* the number of the address it goes to, or -1 */
    int at, length;                     /* text: where in the page's `text` */
    int which;
};

struct page_picture {
    int source, says;                   /* in `words`: its address, and what stands there without it */
    int width, height;                  /* as the page wants it, or 0 */
    struct canvas picture, shown;       /* once it is there; and it at the size on the page, if smaller */
};

struct page {
    char *text;                         /* of all pieces, in UTF-8 */
    int length;
    struct piece *pieces;
    int count;
    char *words;                        /* addresses and names, each with a '\0' */
    int words_length;
    int *links, *places;                /* where in `words` */
    int link_count, place_count;
    struct page_picture *pictures;
    int picture_count;
    char title[128];
    int base;                           /* the address that links start from, in `words`; or -1 */
    bool full;                          /* there was not enough memory for the rest */
};

/* `latin`: it is in Windows-1252, and not in UTF-8, unless it says so itself. */
void page_read_html(struct page *page, const char *html, size_t length, bool latin);
void page_read_text(struct page *page, const char *text, size_t length, bool latin);
/* A page with nothing but this picture. */
void page_show_picture(struct page *page, struct canvas picture);
void page_free(struct page *page);
