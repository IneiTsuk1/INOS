#include "caps.h"
#include "libc.h"
#include "sys/syscall.h"

static const struct { const char *name; int cap; } names[] = {
    { "files", CAP_FILES },         { "read-files", CAP_READ_FILES }, { "users", CAP_USERS },
    { "processes", CAP_PROCESSES }, { "resources", CAP_RESOURCES },   { "mount", CAP_MOUNT },
    { "network", CAP_NETWORK },     { "power", CAP_POWER },           { "display", CAP_DISPLAY },
    { "services", CAP_SERVICES },   { "modules", CAP_MODULES },
};
#define NAMES (sizeof(names) / sizeof(names[0]))

static int ask(int what, int caps) {
    return (int)__syscall_ret(__syscall2(SYS_CAPABILITIES, what, caps));
}

int caps_now(void) { return ask(CAPS_NOW, 0); }
int caps_limit(int caps) { return ask(CAPS_LIMIT, caps); }
int caps_keep(int caps) { return ask(CAPS_KEEP, caps); }

void caps_text(int caps, char *out, size_t size) {
    size_t used = 0;
    if (caps == 0 || caps == CAP_ALL) {
        snprintf(out, size, caps ? "all" : "none");
        return;
    }
    if (size) out[0] = '\0';
    for (size_t i = 0; i < NAMES && used < size; i++) {
        if (caps & names[i].cap) used += (size_t)snprintf(out + used, size - used, "%s%s", used ? "," : "", names[i].name);
    }
}

bool caps_from_text(const char *text, int *caps) {
    *caps = 0;
    if (strcmp(text, "none") == 0) return true;
    if (strcmp(text, "all") == 0) {
        *caps = CAP_ALL;
        return true;
    }
    for (;;) {
        size_t n = strcspn(text, ","), i = 0;
        while (i < NAMES && (strlen(names[i].name) != n || strncmp(names[i].name, text, n) != 0)) i++;
        if (i == NAMES) return false;
        *caps |= names[i].cap;
        if (text[n] == '\0') return true;
        text += n + 1;
    }
}
