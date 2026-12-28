/* System Monitor: what the kernel (machine.h) and init say, read again
   each second. */
#pragma once
#include "libc.h"
#include "machine.h"

#define MOST_SERVICES 32

struct service { char name[32], when[16], state[40]; };

/* What memory is used for (memory.c). */
#define MEMORY_KINDS 8
struct memory {
    unsigned long kb[MEMORY_KINDS];
    int stacks;                         /* the kernel's, */
    unsigned long stack_size, stack_deepest;    /* and how much of one was ever used: bytes */
};

struct canvas;
bool look_at_memory(struct memory *m);
void draw_memory_page(struct canvas *c, const struct memory *m);
void size_words(char *out, size_t size, unsigned long kb);      /* "12.3 MB" */

int look_at_services(struct service *out, int most);
