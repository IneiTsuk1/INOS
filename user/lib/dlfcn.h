/* Shared libraries that a program loads while it runs (docs/shared-libraries.md).
   Only for programs with a dynamic linker: it has these functions. */
#pragma once

#define RTLD_LAZY   1               /* the same as RTLD_NOW: all symbols are looked up at once */
#define RTLD_NOW    2
#define RTLD_NOLOAD 4               /* only if it is there already */
#define RTLD_GLOBAL 0x100           /* libraries that come later may use its symbols */
#define RTLD_LOCAL  0

#define RTLD_DEFAULT ((void *)0)    /* where the program itself finds its symbols */
#define RTLD_NEXT    ((void *)-1)   /* the one after the caller's own: for a function that wraps another */

/* A handle for `path`, or NULL (dlerror says why). A name without '/' is
   looked for in LD_LIBRARY_PATH and /lib. NULL: the program itself. */
void *dlopen(const char *path, int flags);

/* The address of a function or variable in it or in what it needs. */
void *dlsym(void *handle, const char *name);

/* It stays in memory until the program ends, so nothing can still point into it. */
int dlclose(void *handle);

/* What went wrong since the last call of dlerror, or NULL. */
char *dlerror(void);
