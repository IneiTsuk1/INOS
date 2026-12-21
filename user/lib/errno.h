#pragma once
#include "inos/errno.h"

/* Set by a failed call: which error it was. One per process (inos
   programs have one thread). */
extern int errno;

/* The error's name in words, as printf wants it. */
char *strerror(int error);
void perror(const char *prefix);
