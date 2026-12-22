#include <stddef.h>
#include <stdint.h>
#include "menu.h"
#include "heap.h"
#include "path.h"
#include "print.h"
#include "string.h"
#include "user.h"
#include "vfs.h"

/* The desktop's own entries, always there and always last. */
static const struct menu_item own_items[] = {
    { .action = MENU_TERMINAL,     .label = "Terminal",     .new_group = true },
    { .action = MENU_CLOCK,        .label = "Clock" },
    { .action = MENU_TEXT_CONSOLE, .label = "Text console", .new_group = true },
    { .action = MENU_RESTART,      .label = "Restart" },
    { .action = MENU_SHUT_DOWN,    .label = "Shut down" },
};
#define OWN_ITEMS ((int)(sizeof(own_items) / sizeof(own_items[0])))

/* Copy the text from `from` up to `end`, without the spaces around it.
   False if nothing is left, or it does not fit in `size` bytes. */
static bool copy_trimmed(char *out, size_t size, const char *from, const char *end) {
    while (from < end && (*from == ' ' || *from == '\t')) from++;
    while (end > from && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
    size_t length = (size_t)(end - from);
    if (length == 0 || length >= size) return false;
    memcpy(out, from, length);
    out[length] = '\0';
    return true;
}

/* One line, "Label = program arguments". A program with no '/' in its
   name is in /bin, as in the shell. False if the line is not an entry, or
   its program is not on the disk. */
static bool parse_line(const char *line, const char *end, struct menu_item *item) {
    const char *equals = line;
    while (equals < end && *equals != '=') equals++;
    if (equals == end) return false;
    memset(item, 0, sizeof(*item));
    item->action = MENU_PROGRAM;
    char command[sizeof(item->args)];
    if (!copy_trimmed(item->label, sizeof(item->label), line, equals)) return false;
    if (!copy_trimmed(command, sizeof(command), equals + 1, end)) return false;

    size_t name = 0;
    bool has_slash = false;
    while (command[name] && command[name] != ' ') {
        if (command[name] == '/') has_slash = true;
        name++;
    }
    const char *folder = has_slash ? "" : "/bin/";
    size_t prefix = strlen(folder);
    if (prefix + name >= sizeof(item->path)) return false;
    memcpy(item->path, folder, prefix);
    memcpy(item->path + prefix, command, name);
    item->path[prefix + name] = '\0';
    copy_trimmed(item->args, sizeof(item->args), command + name, command + strlen(command));

    struct vfs_node file;
    return vfs_find(item->path, &file) && !file.is_directory;
}

int menu_load(struct menu_item *items) {
    int count = 0;
    struct vfs_node file;
    char *text = NULL;
    if (vfs_find(MENU_FILE, &file) && !file.is_directory) text = (char *)vfs_read_file(&file);
    for (const char *p = text; p && *p && count < MENU_MAX_ITEMS - OWN_ITEMS; ) {
        const char *end = p;
        while (*end && *end != '\n') end++;
        if (*p != '#' && parse_line(p, end, &items[count])) count++;
        p = *end ? end + 1 : end;
    }
    kfree(text);
    memcpy(&items[count], own_items, sizeof(own_items));
    if (count == 0) items[0].new_group = false;        /* nothing above it to part from */
    return count + OWN_ITEMS;
}

bool menu_start_program(const struct menu_item *item) {
    struct vfs_node file;
    if (!vfs_find(item->path, &file) || file.is_directory) {
        kprintf_error("desktop: no such program: %s\n", item->path);
        return false;
    }
    /* No standard input, and what it prints goes to the terminal. */
    struct program_io io = { .env = "HOME=" HOME_DIR "\nUSER=root\n" };
    if (user_run_program(file.name, &file, item->args, HOME_DIR, &io) < 0) {
        kprintf_error("desktop: could not start %s\n", item->path);
        return false;
    }
    return true;
}
