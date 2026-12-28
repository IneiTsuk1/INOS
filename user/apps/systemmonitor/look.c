#include "monitor.h"
#include "service.h"

static struct service *place;
static int found, room;

static void one_service(const char *line) {
    struct service s = { 0 };
    if (found < room && sscanf(line, "%31s %15s %39[^,\n]", s.name, s.when, s.state) == 3) place[found++] = s;
}

int look_at_services(struct service *out, int most) {
    place = out;
    room = most;
    found = 0;
    return init_request(INIT_LIST, "", "", one_service) < 0 ? 0 : found;
}
