#include "catalogue.h"
#include "libc.h"

int catalogue_sources(struct catalogue_source *out, int most) {
    char line[256], *name, *place;
    int count = 0;
    FILE *f = fopen(CATALOGUE_SOURCES, "re");
    while (f && count < most && fgets(line, sizeof(line), f)) {
        if (line[strspn(line, " \t\n")] == '#' || !apps_split(line, &name, &place)) continue;
        struct catalogue_source *s = &out[count];
        if (name[0] == '\0' || name[0] == '.' || strchr(name, '/') || place[0] == '\0' ||
            snprintf(s->name, sizeof(s->name), "%s", name) >= (int)sizeof(s->name) ||
            snprintf(s->place, sizeof(s->place), "%s", place) >= (int)sizeof(s->place)) continue;
        count++;
    }
    if (f) fclose(f);
    return count;
}

bool catalogue_kept(const char *source, char *out, size_t size) {
    char target[128];
    return apps_target(target, sizeof(target)) && snprintf(out, size, "%s/" CATALOGUE_KEPT "/%s", target, source) < (int)size;
}

/* ---- Reading an index ------------------------------------------------------------------ */

static bool number(const char *text, uint64_t *out) {
    size_t digits = strspn(text, "0123456789");
    if (digits == 0 || digits > 18 || text[digits] != '\0') return false;
    *out = strtoull(text, NULL, 10);
    return true;
}

static bool read_digest(const char *text, uint8_t out[SHA256_SIZE]) {
    unsigned byte;
    if (strspn(text, "0123456789abcdef") != 2 * SHA256_SIZE || text[2 * SHA256_SIZE] != '\0') return false;
    for (int i = 0; i < SHA256_SIZE; i++) {
        if (sscanf(text + 2 * i, "%2x", &byte) != 1) return false;
        out[i] = (uint8_t)byte;
    }
    return true;
}

/* "2027-06-30": good to the end of that day. */
static bool read_date(const char *text, time_t *out) {
    struct tm day = { 0 };
    if (sscanf(text, "%d-%d-%d", &day.tm_year, &day.tm_mon, &day.tm_mday) != 3 || day.tm_year < 1970) return false;
    day.tm_year -= 1900;
    day.tm_mon -= 1;
    day.tm_mday += 1;
    *out = timegm(&day);
    return true;
}

/* A plain name, which cannot lead out of the place. */
static bool file_name(const char *name) {
    for (const char *p = name; *p; p++) if (!isalnum((unsigned char)*p) && !strchr("-_.+", *p)) return false;
    return name[0] != '\0' && name[0] != '.';
}

/* One line, about the whole index or its last app. */
static const char *take_line(struct catalogue *c, const struct catalogue_source *source, const struct appsign_key *key, char *line) {
    static const char wrong[] = "a line of its index is wrong";
    char *name, *value;
    if (line[strspn(line, " \t\r")] == '\0' || line[strspn(line, " \t")] == '#') return NULL;
    if (!apps_split(line, &name, &value)) return wrong;
    if (strcmp(name, "package") == 0) {
        struct catalogue_app *more = realloc(c->apps, ((size_t)c->count + 1) * sizeof(*more));
        if (more == NULL) return strerror(ENOMEM);
        c->apps = more;
        struct catalogue_app *a = &c->apps[c->count++];
        memset(a, 0, sizeof(*a));
        a->source = *source;
        memcpy(a->key, key->id, sizeof(a->key));
        return file_name(value) && snprintf(a->package, sizeof(a->package), "%s", value) < (int)sizeof(a->package) ? NULL : wrong;
    }
    if (c->count == 0) {
        if (strcmp(name, "serial") == 0) return number(value, &c->serial) ? NULL : wrong;
        if (strcmp(name, "expires") == 0) return read_date(value, &c->expires) ? NULL : wrong;
        return NULL;                            /* for a newer system */
    }
    struct catalogue_app *a = &c->apps[c->count - 1];
    if (strcmp(name, "app") == 0) return snprintf(a->app.name, sizeof(a->app.name), "%s", value) < (int)sizeof(a->app.name) ? NULL : wrong;
    if (strcmp(name, "size") == 0) return number(value, &a->size) ? NULL : wrong;
    if (strcmp(name, "sha256") == 0) return read_digest(value, a->sha256) ? NULL : wrong;
    return apps_take(&a->app, name, value);
}

static const char *take_text(struct catalogue *c, const struct catalogue_source *source, const struct appsign_key *key, char *text) {
    char *rest = NULL;
    for (char *line = strtok_r(text, "\n", &rest); line; line = strtok_r(NULL, "\n", &rest)) {
        const char *problem = take_line(c, source, key, line);
        if (problem) return problem;
    }
    if (c->serial == 0) return "its index has no serial number";
    /* What this system cannot run (a new permission) is left out. */
    int good = 0;
    for (int i = 0; i < c->count; i++) {
        if (c->apps[i].size > 0 && apps_check(&c->apps[i].app) == NULL) c->apps[good++] = c->apps[i];
    }
    c->count = good;
    return NULL;
}

/* All of the file, with a '\0' behind it. */
static char *read_file(const char *path, size_t *size) {
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    char *data = NULL;
    *size = 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        if (st.st_size > CATALOGUE_INDEX_MAX) errno = EFBIG;
        else data = malloc((size_t)st.st_size + 1);
    } else {
        errno = EINVAL;
    }
    while (data && *size < (size_t)st.st_size) {
        ssize_t n = read(fd, data + *size, (size_t)st.st_size - *size);
        if (n <= 0) break;
        *size += (size_t)n;
    }
    if (data) data[*size] = '\0';
    int error = errno;
    close(fd);
    errno = error;
    return data;
}

const char *catalogue_read(const struct catalogue_source *source, const char *path, struct catalogue *out) {
    struct appsign_key key, by;
    uint64_t content = 0;
    size_t size;
    memset(out, 0, sizeof(*out));
    if (!appsign_key(source->name, &key)) return "there is no key for it in " APPSIGN_KEYS;
    char *data = read_file(path, &size);
    if (data == NULL) return strerror(errno);
    const char *problem = NULL;
    switch (appsign_check_memory(data, size, APPSIGN_INDEX, &by, &content)) {
    case APPSIGN_GOOD:     if (memcmp(by.id, key.id, sizeof(key.id)) != 0) problem = "its index is signed with another key than its own"; break;
    case APPSIGN_STRANGER: problem = "its index is signed with another key than its own"; break;
    case APPSIGN_BAD:      problem = "its index is damaged"; break;
    default:               problem = "its index is not signed"; break;
    }
    if (problem == NULL) {
        data[content] = '\0';
        problem = take_text(out, source, &key, data);
    }
    if (problem == NULL && out->expires && time(NULL) >= out->expires) problem = "its index is out of date";
    free(data);
    if (problem) {
        free(out->apps);
        out->apps = NULL;
        out->count = 0;
    }
    return problem;
}

/* ---- All of them ---------------------------------------------------------------------------- */

static int by_title(const void *a, const void *b) {
    return strcasecmp(((const struct catalogue_app *)a)->app.title, ((const struct catalogue_app *)b)->app.title);
}

struct catalogue_app *catalogue_all(int *count) {
    struct catalogue_source sources[CATALOGUE_SOURCES_MAX];
    struct catalogue_app *all = NULL;
    char path[256];
    int n = catalogue_sources(sources, CATALOGUE_SOURCES_MAX);
    *count = 0;
    for (int i = 0; i < n; i++) {
        struct catalogue one;
        if (!catalogue_kept(sources[i].name, path, sizeof(path)) || catalogue_read(&sources[i], path, &one) != NULL) continue;
        struct catalogue_app *more = one.count ? realloc(all, (size_t)(*count + one.count) * sizeof(*all)) : NULL;
        if (more) {
            all = more;
            memcpy(all + *count, one.apps, (size_t)one.count * sizeof(*all));
            for (int k = 0; k < one.count; k++) all[*count + k].order = i;
            *count += one.count;
        }
        free(one.apps);
    }
    if (*count > 1) qsort(all, (size_t)*count, sizeof(*all), by_title);
    return all;
}

const struct catalogue_app *catalogue_update(const struct app_info *installed, const struct catalogue_app *all, int count) {
    const struct catalogue_app *best = NULL;
    uint8_t key[SHA256_SIZE];
    if (!apps_signer(installed, key)) return NULL;
    for (int i = 0; i < count; i++) {
        if (strcmp(all[i].app.id, installed->id) != 0 || memcmp(all[i].key, key, sizeof(key)) != 0) continue;
        if (apps_compare_versions(all[i].app.version, best ? best->app.version : installed->version) > 0) best = &all[i];
    }
    return best;
}
