/* A library that needs another one (see user/tests/dltest.c). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int second_number;
extern const char *second_text;
extern int second_table[5000];
__attribute__((weak)) void nobody_has_this(void);

static int *const pointer = &second_number;     /* needs a relocation in memory that is then only read */

__attribute__((constructor)) static void begin(void) {
    const char *before = getenv("DLTEST_ORDER");
    setenv("DLTEST_ORDER", before && strcmp(before, "second") == 0 ? "second first" : "wrong", 1);
}

__attribute__((destructor)) static void end(void) {
    if (getenv("DLTEST_GOODBYE")) printf("first ends\n");
}

extern const char *who_is_it(void);

const char *first_asks(void) {
    return who_is_it();
}

int first_number(void) {
    int sum = 0;
    for (int i = 0; i < 5000; i++) sum += second_table[i];
    return *pointer + sum + (nobody_has_this != NULL);
}

const char *first_text(void) {
    return second_text;
}

/* One errno, one stdout and one heap for the program and all of its libraries. */
int first_error(void) {
    return open("/no/such/file", O_RDONLY) == -1 ? errno : 0;
}

char *first_allocates(const char *text) {
    char *copy = malloc(strlen(text) + 1);
    return strcpy(copy, text);
}

int *const *first_pointer(void) {
    return &pointer;
}
