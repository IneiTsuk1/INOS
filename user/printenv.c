/* printenv [NAME]: print an exported variable, or all of them. */
#include "syscall.h"

int main(void) {
    char name[64], value[512];
    bool all = args(name, sizeof(name)) <= 0;
    if (getenv(all ? "" : name, value, sizeof(value)) < 0) {
        return 1;                       /* no such variable: print nothing */
    }
    print(value);
    if (!all) print("\n");
    return 0;
}
