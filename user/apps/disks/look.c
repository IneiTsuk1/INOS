#include "disks.h"

/* Where each volume was mounted when we last saw it. */
static struct { char name[VOLUME_NAME], path[64]; } places[MOST_VOLUMES];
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

int volumes_look(struct volume *out, int most) {
    int count = volumes_list(out, most);
    for (int i = 0; i < count; i++) if (out[i].mounted) remember(&out[i]);
    return count;
}
