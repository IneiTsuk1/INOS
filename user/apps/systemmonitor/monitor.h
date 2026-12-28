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

/* A warning or an error from the system log (messages.c). */
#define MOST_TROUBLES 100
struct trouble {
    int pid;                            /* who said it; 0: the kernel */
    bool error;
    char text[160], when[12], from[16];
};
/* Read what is new, and how many there are; the newest is number 0. */
int look_at_messages(void);
const struct trouble *trouble(int i);
/* Start the Log Viewer, with only what process `pid` said unless it is 0. */
void open_log(int pid);

struct canvas;
bool look_at_memory(struct memory *m);
void draw_memory_page(struct canvas *c, const struct memory *m);
void size_words(char *out, size_t size, unsigned long kb);      /* "12.3 MB" */

int look_at_services(struct service *out, int most);
