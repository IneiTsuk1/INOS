/* Changing which apps are installed, all at once or not at all.

   In the folder of apps, FOLDER/.change has:

       new/NAME     the apps to be installed, whole and checked
       plan         one line for each app: "install NAME", "replace NAME" or
                    "remove NAME", and last "end"
       old/NAME     those that were taken away

   Until `plan` is there nothing has happened, and what is left of a change
   that was cut off is thrown away. Once it is there, all that is needed is on
   the disk, and the rest is only renaming, which can be done again from
   wherever it stopped. If a rename fails, `plan` becomes `undo`, and the same
   way leads back. The disk's journal keeps the order (docs/storage.md), and
   sync() makes a step durable before the next one relies on it.

   At the end .change becomes .old-N, which is deleted after the next start of
   the machine. Programs are read from the disk while they run, and a deleted
   file's blocks are used again at once: so an app that runs keeps its files. */
#include "app.h"
#include "files.h"

#define OLD       ".old-"
#define LOCK_MS   10000                 /* wait this long for another change to end */

static const char *const kinds[] = { "install", "replace", "remove" };

static bool exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

/* The path of `name` in the change's folder. */
static const char *in_change(const struct change *c, const char *name, char out[PATH_MAX]) {
    snprintf(out, PATH_MAX, "%s/%s", c->dir, name);
    return out;
}

/* ---- One at a time ------------------------------------------------------------------------- */

/* Whoever listens on this name works on the user's apps. The kernel takes the
   name away when the program ends, however it does. */
static const char *lock(struct change *c) {
    static char problem[96];
    struct channel_peer who = { 0 };
    char name[32];
    snprintf(name, sizeof(name), "/apps-%u", (unsigned)geteuid());
    for (uint64_t since = uptime(); (c->lock = channel_listen(name)) < 0; usleep(50000)) {
        if (errno != EADDRINUSE) return strerror(errno);
        if (uptime() - since < LOCK_MS) continue;
        int other = channel_connect(name);
        if (other >= 0) {
            channel_peer(other, &who);
            close(other);
        }
        snprintf(problem, sizeof(problem), "program %d is installing or removing apps: try again when it is done", (int)who.pid);
        return problem;
    }
    return NULL;
}

static void unlock(struct change *c) {
    if (c->lock >= 0) close(c->lock);
    c->lock = -1;
}

/* ---- The plan -------------------------------------------------------------------------------- */

static bool write_plan(const struct change *c) {
    char part[PATH_MAX], plan[PATH_MAX];
    FILE *f = fopen(in_change(c, "plan.part", part), "we");
    if (f == NULL) return false;
    for (int i = 0; i < c->count; i++) fprintf(f, "%s %s\n", kinds[c->items[i].kind], c->items[i].name);
    fprintf(f, "end\n");
    if (fclose(f) != 0) return false;
    sync();                             /* the new apps too: all of it, before the name that counts */
    if (rename(part, in_change(c, "plan", plan)) < 0) return false;
    sync();
    return true;
}

static bool read_plan(struct change *c, const char *file) {
    char path[PATH_MAX], line[64], kind[16], name[APP_NAME_MAX];
    bool ended = false, good = true;
    FILE *f = fopen(in_change(c, file, path), "re");
    if (f == NULL) return false;
    c->count = 0;
    while (good && !ended && fgets(line, sizeof(line), f)) {
        if (strcmp(line, "end\n") == 0) {
            ended = true;
            continue;
        }
        size_t k = 0;
        good = c->count < CHANGE_MOST && sscanf(line, "%15s %23s", kind, name) == 2 && strchr(name, '/') == NULL && name[0] != '.';
        while (good && k < 3 && strcmp(kind, kinds[k]) != 0) k++;
        if (k == 3) good = false;
        if (good) {
            struct change_item *item = &c->items[c->count++];
            item->kind = (enum change_kind)k;
            strcpy(item->name, name);
        }
    }
    fclose(f);
    return good && ended;
}

/* ---- Doing it, and undoing it ------------------------------------------------------------------ */

struct places { char here[PATH_MAX], new[PATH_MAX], old[PATH_MAX]; };

static struct places *places_of(const struct change *c, const char *name) {
    static struct places p;
    snprintf(p.here, sizeof(p.here), "%s/%s", c->target, name);
    snprintf(p.new, sizeof(p.new), "%s/new/%s", c->dir, name);
    snprintf(p.old, sizeof(p.old), "%s/old/%s", c->dir, name);
    return &p;
}

/* Both do what is left to do, and nothing if it is done already. */
static bool forward(const struct change *c, const struct change_item *item) {
    const struct places *p = places_of(c, item->name);
    if (item->kind == CHANGE_REMOVE) return !exists(p->here) || rename(p->here, p->old) == 0;
    if (!exists(p->new)) return true;
    if (exists(p->here) && rename(p->here, p->old) < 0) return false;
    return rename(p->new, p->here) == 0;
}

static bool backward(const struct change *c, const struct change_item *item) {
    const struct places *p = places_of(c, item->name);
    bool arrived = item->kind != CHANGE_REMOVE && !exists(p->new) && exists(p->here);
    if (arrived && rename(p->here, p->new) < 0) return false;
    return !exists(p->old) || rename(p->old, p->here) == 0;
}

/* Out of the way, in one step, with the plan in it. */
static bool put_aside(const struct change *c) {
    char old[PATH_MAX];
    for (int n = 1; n < 10000; n++) {
        snprintf(old, sizeof(old), "%s/" OLD "%d", c->target, n);
        if (!exists(old)) return rename(c->dir, old) == 0;
    }
    return false;
}

static const char *go_back(const struct change *c) {
    for (int i = c->count - 1; i >= 0; i--) if (!backward(c, &c->items[i])) return strerror(errno);
    sync();
    return put_aside(c) ? NULL : strerror(errno);
}

static const char *go_forward(const struct change *c) {
    for (int i = 0; i < c->count; i++) if (!forward(c, &c->items[i])) return strerror(errno);
    sync();
    return put_aside(c) ? NULL : strerror(errno);
}

/* With the lock: is there one that was cut off? Then end it, one way or the other. */
static const char *finish_last(struct change *c) {
    char path[PATH_MAX];
    if (!exists(c->dir)) return NULL;
    bool undo = exists(in_change(c, "undo", path)), plan = exists(in_change(c, "plan", path));
    if (!undo && !plan) {               /* it had not begun */
        int error = files_delete(c->dir, NULL);
        return error ? strerror(error) : NULL;
    }
    if (!read_plan(c, undo ? "undo" : "plan")) return "a change that was cut off has a damaged plan";
    const char *problem = undo ? go_back(c) : go_forward(c);
    if (problem == NULL) fprintf(stderr, "app: %s the change that was cut off (%d app%s)\n",
                                 undo ? "undid" : "finished", c->count, c->count == 1 ? "" : "s");
    c->count = 0;
    return problem;
}

/* Delete what was put aside before the machine started: no program can still
   be running from it. The clock and the time since the start may drift apart a little. */
static void delete_old(const struct change *c) {
    char path[PATH_MAX], names[16][32];
    struct stat st;
    time_t up = (time_t)(uptime() / 1000), started = time(NULL) - up - up / 1000 - 60;
    int count = 0;
    DIR *d = opendir(c->target);
    for (struct dirent *e; d && count < 16 && (e = readdir(d)) != NULL; ) {
        if (strncmp(e->d_name, OLD, strlen(OLD)) == 0 && strlen(e->d_name) < sizeof(names[0])) strcpy(names[count++], e->d_name);
    }
    if (d) closedir(d);
    for (int i = 0; i < count; i++) {
        snprintf(path, sizeof(path), "%s/%s", c->target, names[i]);
        if (lstat(path, &st) == 0 && st.st_mtime < started) files_delete(path, NULL);
    }
}

/* ---- For the others ------------------------------------------------------------------------------ */

static const char *find_places(struct change *c) {
    memset(c, 0, sizeof(*c));
    c->lock = -1;
    if (!apps_target(c->target, sizeof(c->target))) return strerror(errno);
    snprintf(c->dir, sizeof(c->dir), "%s/.change", c->target);
    return NULL;
}

const char *change_begin(struct change *c) {
    char path[PATH_MAX];
    const char *problem = find_places(c);
    if (problem) return problem;
    if (mkdir(c->target, 0755) < 0 && errno != EEXIST) return strerror(errno);
    if ((problem = lock(c)) != NULL) return problem;
    problem = finish_last(c);
    if (problem == NULL) {
        delete_old(c);
        if (mkdir(c->dir, 0700) < 0 || mkdir(in_change(c, "new", path), 0700) < 0 ||
            mkdir(in_change(c, "old", path), 0700) < 0) problem = strerror(errno);
    }
    if (problem) unlock(c);
    return problem;
}

bool change_new_place(const struct change *c, const char *name, char *out, size_t size) {
    return snprintf(out, size, "%s/new/%s", c->dir, name) < (int)size;
}

const char *change_add(struct change *c, enum change_kind kind, const char *name) {
    if (c->count == CHANGE_MOST) return "that is too many apps at once";
    struct change_item *item = &c->items[c->count++];
    item->kind = kind;
    snprintf(item->name, sizeof(item->name), "%s", name);
    return NULL;
}

void change_cancel(struct change *c) {
    files_delete(c->dir, NULL);
    unlock(c);
}

const char *change_commit(struct change *c) {
    char plan[PATH_MAX], undo[PATH_MAX];
    const char *problem = NULL;
    in_change(c, "plan", plan);
    if (!write_plan(c)) {
        problem = strerror(errno);
        if (!exists(plan)) {
            change_cancel(c);
            return problem;
        }
    }
    if (problem == NULL) problem = go_forward(c);
    /* If this fails too, the plan stays, and the next `app` ends it. */
    if (problem && exists(plan) && rename(plan, in_change(c, "undo", undo)) == 0) go_back(c);
    unlock(c);
    return problem;
}

const char *change_recover(void) {
    struct change c;
    const char *problem = find_places(&c);
    if (problem || !exists(c.target)) return problem;
    if ((problem = lock(&c)) != NULL) return problem;
    problem = finish_last(&c);
    if (problem == NULL) delete_old(&c);
    unlock(&c);
    return problem;
}
