#include "manifest.h"
#include "heap.h"
#include "path.h"
#include "string.h"
#include "vfs.h"
#include "inos/permissions.h"

static const struct permission {
    const char *name;
    uint32_t allows;
} permissions[] = {
#define PERMISSION(name, allows, words) { name, allows },
    APP_PERMISSIONS(PERMISSION)
#undef PERMISSION
};

static bool is_space(char c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

/* A piece of the text, which has no '\0' of its own. */
struct piece {
    const char *start;
    size_t length;
};

static struct piece trim(struct piece p) {
    while (p.length && is_space(p.start[0])) p.start++, p.length--;
    while (p.length && is_space(p.start[p.length - 1])) p.length--;
    return p;
}

static bool same(struct piece p, const char *text) {
    return p.length == strlen(text) && memcmp(p.start, text, p.length) == 0;
}

/* "files network": what is left to deny. A word that we do not know allows
   nothing. */
static uint32_t denied_by_list(struct piece list) {
    uint32_t denied = DENY_ALL;
    while ((list = trim(list)).length) {
        struct piece word = { list.start, 0 };
        while (word.length < list.length && !is_space(word.start[word.length])) word.length++;
        for (size_t i = 0; i < sizeof(permissions) / sizeof(permissions[0]); i++) {
            if (same(word, permissions[i].name)) denied &= ~permissions[i].allows;
        }
        list.start += word.length;
        list.length -= word.length;
    }
    return denied;
}

uint32_t manifest_denied(const char *text, size_t length) {
    uint32_t denied = DENY_ALL;                 /* asks for nothing: gets nothing */
    for (size_t at = 0; at < length; ) {
        struct piece line = { text + at, 0 };
        while (at + line.length < length && line.start[line.length] != '\n') line.length++;
        at += line.length + 1;
        line = trim(line);
        if (line.length == 0 || line.start[0] == '#') continue;
        size_t equals = 0;
        while (equals < line.length && line.start[equals] != '=') equals++;
        if (equals == line.length) continue;
        struct piece key = { line.start, equals };
        struct piece value = { line.start + equals + 1, line.length - equals - 1 };
        if (same(trim(key), "permissions")) denied = denied_by_list(value);     /* the last one counts */
    }
    return denied;
}

/* `text` starts with `start`: how long that is, or 0. */
static size_t starts(const char *text, const char *start) {
    size_t length = strlen(start);
    return memcmp(text, start, length) == 0 ? length : 0;
}

size_t manifest_folder(const char *path) {
    size_t length = strlen(path);
    for (size_t i = 0; i < length; i++) {
        /* "/apps/" at the start, or "/.apps/" anywhere. */
        size_t n = 0;
        if (i == 0 && length > sizeof(APPS_DIR)) n = starts(path, APPS_DIR "/");
        if (n == 0 && length - i > sizeof(APPS_OWN_DIR) + 1) n = starts(path + i, "/" APPS_OWN_DIR "/");
        if (n == 0) continue;
        size_t end = i + n;
        while (path[end] != '\0' && path[end] != '/') end++;
        return path[end] == '/' ? end : 0;      /* a file right in there is no app's */
    }
    return 0;
}

/* The limits of the app whose folder is the first `length` characters of
   `path`. If they cannot be read, it may do nothing special at all. */
static uint32_t read_denied(const char *path, size_t length) {
    char name[PATH_MAX];
    struct vfs_node file;
    if (length + sizeof("/" MANIFEST_NAME) > sizeof(name)) return DENY_ALL;
    memcpy(name, path, length);
    memcpy(name + length, "/" MANIFEST_NAME, sizeof("/" MANIFEST_NAME));
    if (!vfs_find(name, &file) || file.is_directory || file.size > MANIFEST_MAX) return DENY_ALL;
    char *text = kmalloc(MANIFEST_MAX);
    if (text == NULL) return DENY_ALL;
    int64_t n = vfs_read(&file, 0, text, file.size);
    uint32_t denied = n > 0 ? manifest_denied(text, (size_t)n) : DENY_ALL;
    kfree(text);
    return denied;
}

bool manifest_find_program(const char *path, struct vfs_node *file, struct program_app *app) {
    /* Where it really is: a symbolic link elsewhere does not take an app
       out of its folder. */
    char real[PATH_MAX];
    if (!vfs_find_real(path, file, real)) return false;
    size_t folder = manifest_folder(real);
    app->denied = folder ? read_denied(real, folder) : 0;
    memcpy(app->folder, real, folder);          /* it is shorter than `real` */
    app->folder[folder] = '\0';
    memcpy(app->path, real, sizeof(app->path));
    return true;
}
