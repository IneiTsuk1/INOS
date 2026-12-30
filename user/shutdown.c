/* shutdown [-r | -s]: end every program, sync the disks, and switch the machine
   off, or restart it with -r. With -s it only sleeps, and every program goes on
   when somebody wakes it. Root only: on the desktop, the launcher does it for
   everyone. */
#include "libc.h"
#include "service.h"

int main(int argc, char **argv) {
    enum init_message_type what = INIT_POWER_OFF;
    if (argc == 2 && strcmp(argv[1], "-r") == 0) what = INIT_RESTART_MACHINE;
    else if (argc == 2 && strcmp(argv[1], "-s") == 0) what = INIT_SLEEP;
    else if (argc > 1) {
        fprintf(stderr, "Usage: shutdown [-r | -s]\n");
        return 2;
    }
    if (init_request(what, "", "", NULL) < 0) {
        fprintf(stderr, "shutdown: %s\n", strerror(errno));
        return 1;
    }
    return 0;                       /* init goes on from here */
}
