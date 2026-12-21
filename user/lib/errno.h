#pragma once
#include "inos/errno.h"

/* Set by a failed call: which error it was. One per thread (in its
   pthread block, pthread.h). */
int *__errno_location(void);
#define errno (*__errno_location())

/* The error's name in words, as printf wants it. */
char *strerror(int error);
void perror(const char *prefix);
