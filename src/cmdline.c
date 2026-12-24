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
