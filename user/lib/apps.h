/* Lists of programs, for the launcher and the dock. One a line:
       Label = program arguments
   A program without a '/' in its name is in /bin. Its icon is the one with
   its name. Lines that start with '#' are comments. */
#pragma once
#include <stdbool.h>

struct app {
    char label[24];
    char command[96];               /* the program's path and its arguments */
    char icon[32];
};

/* Read a list: how many, at most `most`. Programs that are not there are
   left out. No such file: 0. */
int apps_load(const char *file, struct app *apps, int most);
