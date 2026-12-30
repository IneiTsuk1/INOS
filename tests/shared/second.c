/* What first.so needs (see user/tests/dltest.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int second_number = 40;
const char *second_text = "from the second";
int second_table[5000];                         /* .bss, longer than a page */

__attribute__((constructor)) static void begin(void) {
    setenv("DLTEST_ORDER", "second", 1);
    second_number += 2;
}

__attribute__((destructor)) static void end(void) {
    if (getenv("DLTEST_GOODBYE")) printf("second ends\n");
}

/* A name that dltest has too: when first.so asks for it, the program's goes first. */
const char *who_is_it(void) {
    return "second";
}
