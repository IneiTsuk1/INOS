/* whoami: the name of the user this runs as (its effective id). */
#include "libc.h"

int main(void) {
    uid_t id = geteuid();
    struct passwd *pw = getpwuid(id);
    if (pw) printf("%s\n", pw->pw_name);
    else printf("%u\n", id);
    return 0;
}
