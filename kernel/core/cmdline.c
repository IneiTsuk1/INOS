#include <stddef.h>
#include "cmdline.h"
#include "limine.h"
#include "string.h"

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_cmdline_request cmdline_request = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID,
    .revision = 0,
};

const char *cmdline_text(void) {
    if (cmdline_request.response == NULL || cmdline_request.response->cmdline == NULL) return "";
    return cmdline_request.response->cmdline;
}

void cmdline_value(const char *name, char *out, size_t size) {
    size_t length = strlen(name);
    out[0] = '\0';
    for (const char *p = cmdline_text(); *p; ) {
        while (*p == ' ') p++;
        const char *start = p;
        while (*p && *p != ' ') p++;
        if (strncmp(start, name, length) != 0 || start[length] != '=') continue;
        size_t n = (size_t)(p - start) - length - 1;
        if (n >= size) return;
        memcpy(out, start + length + 1, n);
        out[n] = '\0';
        return;
    }
}

bool cmdline_has(const char *word) {
    const char *p = cmdline_text();
    size_t length = strlen(word);
    while (*p) {
        while (*p == ' ') p++;
        const char *start = p;
        while (*p && *p != ' ') p++;
        if ((size_t)(p - start) == length && strncmp(start, word, length) == 0) return true;
    }
    return false;
}
