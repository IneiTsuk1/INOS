/* See storage.h. */
#include "storage.h"
#include "libc.h"
#include "sys/statvfs.h"

/* Names go into commands: nothing in them may mean something there. */
static bool plain(const char *text) {
    if (text[0] == '\0') return false;
    for (; *text; text++) if (!isalnum((unsigned char)*text) && !strchr(".-_", *text)) return false;
    return true;
}

static struct volume *with_name(struct volume *all, int count, const char *name) {
    for (int i = 0; i < count; i++) if (strcmp(all[i].name, name) == 0) return &all[i];
    return NULL;
}

int volumes_list(struct volume *out, int most) {
    char line[200], source[VOLUME_NAME], type[VOLUME_NAME], path[64], mode[4];
    int count = 0;
    FILE *f = fopen("/proc/volumes", "re");
    if (f == NULL) return -1;
    while (fgets(line, sizeof(line), f)) {
        struct volume v = { 0 };
        if (sscanf(line, "disk %15s %15s %lu %3s %lu %43[^\n]", v.name, v.whole, &v.kb, mode, &v.failed, v.model) == 6) {
            if (count == most || !plain(v.name)) continue;
            v.read_only = strcmp(mode, "ro") == 0;
            struct volume *whole = with_name(out, count, v.whole);
            if (whole) whole->parts++;
            else v.whole[0] = '\0';
            out[count++] = v;
        } else if (sscanf(line, "holds %15s %7s %15s", source, type, path) == 3) {
            struct volume *on = with_name(out, count, source);
            if (on == NULL) continue;
            snprintf(on->holds, sizeof(on->holds), "%s", type);
            on->ours = strcmp(path, "inos") == 0;
        } else if (sscanf(line, "opened %15s %15s", source, type) == 2) {
            struct volume *on = with_name(out, count, source);
            if (on) snprintf(on->under, sizeof(on->under), "%s", type);
        } else if (sscanf(line, "mount %15s %15s %*d %63[^\n]", source, type, path) == 3) {
            struct volume *on = with_name(out, count, source);
            if (on == NULL) continue;           /* /proc and such */
            on->mounted = true;
            snprintf(on->path, sizeof(on->path), "%s", path);
            snprintf(on->type, sizeof(on->type), "%s", type);
        }
    }
    fclose(f);
    for (int i = 0; i < count; i++) {
        struct volume *v = &out[i];
        struct statvfs st;
        if (!v->mounted || statvfs(v->path, &st) < 0 || st.f_blocks == 0) continue;
        v->counted = true;
        v->room = st.f_blocks * st.f_frsize;
        v->used = (st.f_blocks - st.f_bfree) * st.f_frsize;
        bool only_read = strcmp(v->holds, "ext4") == 0 || strcmp(v->holds, "ntfs") == 0;
        v->can_change = !v->read_only && (st.f_flag & ST_RDONLY) && !only_read;
        v->read_only = v->read_only || (st.f_flag & ST_RDONLY);
    }
    return count;
}

/* Itself, not what it is a part of. */
static bool is_held(const struct volume *all, int count, const char *name) {
    for (int i = 0; i < count; i++) {
        if (all[i].mounted && strcmp(all[i].name, name) == 0) return true;
        if (all[i].under[0] && strcmp(all[i].under, name) == 0) return true;
    }
    return false;
}

bool volume_in_use(const struct volume *all, int count, const char *name) {
    if (is_held(all, count, name)) return true;
    for (int i = 0; i < count; i++) {
        const struct volume *v = &all[i];
        if (strcmp(v->name, name) == 0 && v->whole[0] && is_held(all, count, v->whole)) return true;
        if (strcmp(v->whole, name) == 0 && is_held(all, count, v->name)) return true;
    }
    return false;
}

void volume_title(const struct volume *v, char *out, size_t size) {
    static const struct { const char *start, *words; } kinds[] = {
        { "usb", "USB disk" }, { "nvme", "NVMe disk" }, { "ata", "Hard disk" }, { "sd", "SATA disk" }, { "vd", "Virtual disk" }, { "crypt", "Unlocked disk" },
    };
    const char *words = "Disk";
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (strncmp(v->name, kinds[i].start, strlen(kinds[i].start)) == 0) {
            words = kinds[i].words;
            break;
        }
    }
    if (v->whole[0] == '\0') {
        snprintf(out, size, "%s", words);
        return;
    }
    const char *part = v->name + strlen(v->whole);      /* "1" of sda1, "p1" of usb0p1 */
    snprintf(out, size, "%s, part %s", words, part + (*part == 'p'));
}
