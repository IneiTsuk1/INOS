#include "disks.h"

/* Where each volume was mounted when we last saw it. */
static struct { char name[NAME_ROOM], path[64]; } places[MOST_VOLUMES];
static int place_count;

static bool plain(const char *text) {
    if (text[0] == '\0') return false;
    for (; *text; text++) if (!isalnum((unsigned char)*text) && !strchr("/.-_", *text)) return false;
    return true;
}

static void remember(const struct volume *v) {
    int i = 0;
    while (i < place_count && strcmp(places[i].name, v->name) != 0) i++;
    if (i == MOST_VOLUMES || !plain(v->path)) return;
    if (i == place_count) place_count++;
    snprintf(places[i].name, sizeof(places[i].name), "%s", v->name);
    snprintf(places[i].path, sizeof(places[i].path), "%s", v->path);
}

void volume_place(const struct volume *v, char *out, size_t size) {
    snprintf(out, size, "/mnt/%s", v->name);
    for (int i = 0; i < place_count; i++) {
        if (strcmp(places[i].name, v->name) == 0) snprintf(out, size, "%s", places[i].path);
    }
}

static struct volume *with_name(struct volume *all, int count, const char *name) {
    for (int i = 0; i < count; i++) if (strcmp(all[i].name, name) == 0) return &all[i];
    return NULL;
}

int volumes_look(struct volume *out, int most) {
    char line[200], source[NAME_ROOM], type[NAME_ROOM], path[64], mode[4];
    struct statvfs st;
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
        } else if (sscanf(line, "mount %15s %15s %*d %63[^\n]", source, type, path) == 3) {
            struct volume *on = with_name(out, count, source);
            if (on == NULL) continue;           /* /proc and such */
            on->mounted = true;
            snprintf(on->path, sizeof(on->path), "%s", path);
            snprintf(on->type, sizeof(on->type), "%s", type);
            remember(on);
        }
    }
    fclose(f);
    for (int i = 0; i < count; i++) {
        struct volume *v = &out[i];
        if (!v->mounted || statvfs(v->path, &st) < 0 || st.f_blocks == 0) continue;
        v->counted = true;
        v->room = st.f_blocks * st.f_frsize;
        v->used = (st.f_blocks - st.f_bfree) * st.f_frsize;
        v->read_only = v->read_only || (st.f_flag & ST_RDONLY);
    }
    return count;
}

void volume_title(const struct volume *v, char *out, size_t size) {
    static const struct { const char *start, *words; } kinds[] = {
        { "usb", "USB disk" }, { "nvme", "NVMe disk" }, { "ata", "Hard disk" }, { "sd", "SATA disk" }, { "vd", "Virtual disk" },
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
