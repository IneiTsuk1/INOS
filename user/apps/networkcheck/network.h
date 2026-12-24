/* Network: how this machine is connected, and the questions that find out
   what is wrong when it is not. */
#pragma once
#include "libc.h"

/* What /proc/net and /proc/netcard say. */
struct card {
    bool there, linked;                 /* a network card; its cable */
    char address[16], netmask[16], router[16], dns[16];     /* or "" */
    char mac[18];
    unsigned lease;                     /* seconds; 0: not from DHCP */
    unsigned long sent, received;       /* frames */
};
void card_look(struct card *out);

/* ---- Questions ----
   They take seconds, so a thread of its own asks them. It adds a line for each
   answer, and the window shows them as they come. */
#define MOST_LINES 40

enum verdict { WAITING, GOOD, BAD, PLAIN };

struct line {
    enum verdict verdict;
    char text[80], note[48];
};

enum question { CHECK, PING, LOOK_UP };

/* Start one. False if one is still being asked. `host` is for PING and LOOK_UP. */
bool ask(enum question what, const char *host);
void ask_stop(void);                    /* it ends soon */
bool asking(void);

/* Copy what there is by now: how many lines. `advice` gets what it comes down
   to, in a sentence, or "". */
int answers(struct line *out, int most, char *advice, size_t size);
