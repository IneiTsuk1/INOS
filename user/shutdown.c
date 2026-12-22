/* shutdown [-r]: end every program, sync the disks, and switch the machine
   off, or restart it with -r. Root only: on the desktop, the start menu
   does it for everyone. */
#include "libc.h"
#include "service.h"

int main(int argc, char **argv) {
    bool restart = argc == 2 && strcmp(argv[1], "-r") == 0;
    if (argc > 1 && !restart) {
        fprintf(stderr, "Usage: shutdown [-r]\n");
        return 2;
    }
    if (init_request(restart ? INIT_RESTART_MACHINE : INIT_POWER_OFF, "", "", NULL) < 0) {
        fprintf(stderr, "shutdown: %s\n", strerror(errno));
        return 1;
    }
    return 0;                       /* init goes on from here */
}
