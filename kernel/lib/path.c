#include "path.h"
#include "string.h"
#include "vfs.h"

bool path_resolve(const char *cwd, const char *input, char *out) {
    /* First glue together the whole path, unresolved. */
    char joined[PATH_MAX * 2];
    size_t length = 0;
    const char *start;
    if (input[0] == '~' && (input[1] == '\0' || input[1] == '/')) {
        start = HOME_DIR;                         /* "~/x" is "/home/x" */
        input++;
    } else if (input[0] == '/') {
        start = "";
    } else {
        start = cwd;
    }
    size_t start_length = strlen(start), input_length = strlen(input);
    if (start_length + input_length + 2 > sizeof(joined)) return false;
    memcpy(joined, start, start_length);
    length = start_length;
    joined[length++] = '/';
    memcpy(joined + length, input, input_length + 1);

    /* Then copy it name by name, dropping "." and taking a name off for "..". */
    size_t used = 0;
    const char *p = joined;
    while (*p) {
        while (*p == '/') p++;
        if (*p == '\0') break;
        size_t n = 0;
        while (p[n] && p[n] != '/') n++;
        if (n == 1 && p[0] == '.') {
            /* "." is where we are already */
        } else if (n == 2 && p[0] == '.' && p[1] == '.') {
            while (used > 0 && out[used - 1] != '/') used--;   /* back over the name */
            if (used > 0) used--;                                /* and its '/' */
        } else {
            if (used + 1 + n + 1 > PATH_MAX) return false;
            out[used++] = '/';
            memcpy(out + used, p, n);
            used += n;
        }
        p += n;
    }
    if (used == 0) out[used++] = '/';            /* everything cancelled out: the root */
    out[used] = '\0';
    return true;
}

/* ---- Names of other systems ------------------------------------------------- */

size_t name_fits(const char *name, size_t length) {
    if (length < VFS_NAME_MAX) return length;
    length = VFS_NAME_MAX - 1;
    while (length > 0 && ((uint8_t)name[length] & 0xC0) == 0x80) length--;      /* the middle of a character */
    return length;
}

bool name_is(const char *wanted, size_t wanted_length, const char *found, size_t found_length) {
    if (wanted_length != found_length && wanted_length != name_fits(found, found_length)) return false;
    return memcmp(wanted, found, wanted_length) == 0;
}

size_t name_from_utf16(const uint8_t *text, size_t count, char *out) {
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t c = (uint32_t)text[2 * i] | (uint32_t)text[2 * i + 1] << 8;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < count) {
            uint32_t low = (uint32_t)text[2 * i + 2] | (uint32_t)text[2 * i + 3] << 8;
            if (low >= 0xDC00 && low < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                i++;
            }
        }
        if (c == 0 || c == '/' || (c >= 0xD800 && c < 0xE000)) c = '?';
        if (c < 0x80) {
            out[n++] = (char)c;
        } else if (c < 0x800) {
            out[n++] = (char)(0xC0 | c >> 6);
            out[n++] = (char)(0x80 | (c & 63));
        } else if (c < 0x10000) {
            out[n++] = (char)(0xE0 | c >> 12);
            out[n++] = (char)(0x80 | (c >> 6 & 63));
            out[n++] = (char)(0x80 | (c & 63));
        } else {
            out[n++] = (char)(0xF0 | c >> 18);
            out[n++] = (char)(0x80 | (c >> 12 & 63));
            out[n++] = (char)(0x80 | (c >> 6 & 63));
            out[n++] = (char)(0x80 | (c & 63));
        }
    }
    out[n] = '\0';
    return n;
}

int name_to_utf16(const char *name, size_t length, uint16_t *out, int most) {
    static const uint32_t smallest[] = { 0, 0x80, 0x800, 0x10000 };
    int n = 0;
    for (size_t i = 0; i < length; ) {
        uint8_t first = (uint8_t)name[i++];
        int more = first < 0x80 ? 0 : (first & 0xE0) == 0xC0 ? 1 : (first & 0xF0) == 0xE0 ? 2 : (first & 0xF8) == 0xF0 ? 3 : -1;
        if (more < 0) return -1;
        uint32_t c = more == 0 ? first : first & (0x3Fu >> more);
        for (int k = 0; k < more; k++) {
            if (i == length || ((uint8_t)name[i] & 0xC0) != 0x80) return -1;
            c = c << 6 | ((uint8_t)name[i++] & 0x3F);
        }
        if (c < smallest[more] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return -1;
        if (n + (c >= 0x10000 ? 2 : 1) > most) return -1;
        if (c >= 0x10000) {
            out[n++] = (uint16_t)(0xD800 + ((c - 0x10000) >> 10));
            out[n++] = (uint16_t)(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            out[n++] = (uint16_t)c;
        }
    }
    return n;
}

void parent_of(const char *path, char *parent) {
    size_t length = strlen(path), cut = 0;
    for (size_t i = 0; i < length; i++) if (path[i] == '/') cut = i;
    memcpy(parent, path, cut);
    parent[cut] = '\0';
    if (cut == 0) memcpy(parent, "/", 2);
}
