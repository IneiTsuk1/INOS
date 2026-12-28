/* service: list what init runs in the background, or start and stop it. */
#include "libc.h"
#include "service.h"

static void print_line(const char *text) {
    puts(text);
}

static bool explained;

static void print_reason(const char *text) {
    fprintf(stderr, "service: %s\n", text);
    explained = true;
}

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "list", *name = argc > 2 ? argv[2] : "";
    int result = 0;
    if (argc <= 2 && strcmp(what, "list") == 0) {
        result = init_request(INIT_LIST, "", "", print_line);
    } else if ((argc == 3 || argc == 4) && strcmp(what, "start") == 0) {
        result = init_request(INIT_START_SERVICE, name, argc == 4 ? argv[3] : "", print_reason);
    } else if (argc == 3 && strcmp(what, "stop") == 0) {
        result = init_request(INIT_STOP_SERVICE, name, "", print_reason);
    } else if (argc == 3 && strcmp(what, "restart") == 0) {
        result = init_request(INIT_STOP_SERVICE, name, "", print_reason);
        if (result == 0) result = init_request(INIT_START_SERVICE, name, "", print_reason);
    } else if (argc == 2 && strcmp(what, "reload") == 0) {
        result = init_request(INIT_RELOAD, "", "", print_reason);
    } else {
        fprintf(stderr, "Usage: service                        list them\n"
                        "       service start NAME [ARGUMENT]\n"
                        "       service stop|restart NAME\n"
                        "       service reload                 read /etc/services again\n");
        return 2;
    }
    if (result == 0) return 0;
    if (explained) return 1;
    if (errno == ENOENT) fprintf(stderr, "service: there is no service %s (see /etc/services)\n", name);
    else if (errno == EBUSY) fprintf(stderr, "service: %s runs already\n", name);
    else if (errno == ECONNREFUSED) fprintf(stderr, "service: init does not run\n");
    else fprintf(stderr, "service: %s %s: %s\n", what, name, strerror(errno));
    return 1;
}
