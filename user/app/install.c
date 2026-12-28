/* Installing, updating and removing apps, with what they need. */
#include "app.h"
#include "files.h"

#define MOST_BYTES (256u << 20)         /* in a package */

/* The apps of the change that is being made. */
static struct planned {
    struct app_info app;                /* where it is now: in the change's folder */
    bool there;                         /* it takes the place of an older one */
} planned[CHANGE_MOST];
static int planned_count;

static struct app_info *installed;
static int installed_count;
static struct catalogue_app *offers;
static int offer_count;

/* ---- Catalogues ------------------------------------------------------------------------- */

static const char *refresh_one(const struct catalogue_source *source) {
    char kept[256], new[280];
    struct catalogue now, before;
    if (!catalogue_kept(source->name, kept, sizeof(kept))) return strerror(errno);
    snprintf(new, sizeof(new), "%.*s/.new-%d", (int)(strrchr(kept, '/') - kept), kept, (int)getpid());
    unlink(new);
    const char *problem = fetch(source->place, CATALOGUE_INDEX, new, CATALOGUE_INDEX_MAX);
    if (problem) return problem;
    problem = catalogue_read(source, new, &now);
    catalogue_read(source, kept, &before);
    /* An old index is signed as well as a new one. Whoever sends it would
       hide that there is an update. */
    if (problem == NULL && now.serial < before.serial) problem = "its index is older than the one we have";
    if (problem == NULL && rename(new, kept) < 0) problem = strerror(errno);
    free(now.apps);
    free(before.apps);
    if (problem) unlink(new);
    return problem;
}

int refresh(void) {
    struct catalogue_source sources[CATALOGUE_SOURCES_MAX];
    char target[128], folder[160];
    int result = 0, count = catalogue_sources(sources, CATALOGUE_SOURCES_MAX);
    if (!apps_target(target, sizeof(target))) return complain("catalogues", strerror(errno));
    snprintf(folder, sizeof(folder), "%s/" CATALOGUE_KEPT, target);
    if ((mkdir(target, 0755) < 0 && errno != EEXIST) || (mkdir(folder, 0755) < 0 && errno != EEXIST)) return complain(folder, strerror(errno));
    for (int i = 0; i < count; i++) {
        const char *problem = refresh_one(&sources[i]);
        if (problem) result = complain(sources[i].name, problem);
    }
    return result;
}

/* What can be installed, as new as we can get it. A source that cannot be
   reached has what it had the last time. */
static void look_for_offers(void) {
    static bool done;
    if (done) return;
    done = true;
    refresh();
    offers = catalogue_all(&offer_count);
}

/* Is it in the folder that this user changes? Root's are everyone's. */
static bool in_our_folder(const struct app_info *app) {
    return app->own == (geteuid() != 0);
}

static const struct app_info *installed_one(const char *name, const char *id) {
    for (int i = 0; i < installed_count; i++) {
        if ((name && strcmp(installed[i].name, name) == 0) || (id && strcmp(installed[i].id, id) == 0)) return &installed[i];
    }
    return NULL;
}

/* The best offer with this short name or this id: from the source that the
   installed one came from, or the first in the list that has it. */
static const struct catalogue_app *find_offer(const char *name, const char *id, const char *version) {
    const struct catalogue_app *best = NULL;
    const struct app_info *have = installed_one(name, id);
    uint8_t key[SHA256_SIZE];
    bool one_key = have && apps_signer(have, key);
    look_for_offers();
    for (int i = 0; i < offer_count; i++) {
        const struct catalogue_app *o = &offers[i];
        if ((name && strcmp(o->app.name, name) != 0) || (id && strcmp(o->app.id, id) != 0)) continue;
        if (one_key && memcmp(o->key, key, sizeof(key)) != 0) continue;
        if (apps_compare_versions(o->app.version, version) < 0) continue;
        if (best == NULL || o->order < best->order ||
            (o->order == best->order && apps_compare_versions(o->app.version, best->app.version) > 0)) best = o;
    }
    return best;
}

const struct catalogue_app *offered(const char *name) {
    return find_offer(name, NULL, "");
}

int available(void) {
    int count;
    int result = refresh();
    struct catalogue_app *all = catalogue_all(&count);
    installed = apps_installed(&installed_count);
    for (int i = 0; i < count; i++) {
        const struct app_info *app = &all[i].app, *have = installed_one(NULL, app->id);
        const char *state = have == NULL ? "-" : apps_compare_versions(app->version, have->version) > 0 ? "update" : "installed";
        printf("%-16s %-10s %-10s %-10s %s\n", app->name, app->version, state, all[i].source.name, app->title);
    }
    free(all);
    free(installed);
    return result;
}

/* ---- One package ----------------------------------------------------------------------------- */

static bool has_digest(int fd, const uint8_t digest[SHA256_SIZE]) {
    uint8_t buffer[4096], got[SHA256_SIZE];
    struct sha256 hash;
    ssize_t n;
    sha256_init(&hash);
    if (lseek(fd, 0, SEEK_SET) < 0) return false;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0) sha256_update(&hash, buffer, (size_t)n);
    sha256_final(&hash, got);
    return n == 0 && memcmp(got, digest, sizeof(got)) == 0;
}

/* Get the package file `from`, or the one offered, and unpack it in WORK/unpack.
   It is copied first, and only the copy is looked at: whoever owns the file
   could change it after we checked it. */
static const char *bring_package(const char *from, const struct catalogue_app *offer, const char *work, char *name, size_t name_size,
                                 enum appsign *result, struct appsign_key *by) {
    char copy[PATH_MAX], real[PATH_MAX], into[PATH_MAX];
    uint64_t content;
    const char *problem;
    snprintf(copy, sizeof(copy), "%s/package", work);
    snprintf(into, sizeof(into), "%s/unpack", work);
    if (offer) problem = fetch(offer->source.place, offer->package, copy, offer->size);
    else problem = realpath(from, real) ? fetch("/", real + 1, copy, MOST_BYTES) : strerror(errno);
    if (problem) return problem;
    int fd = open(copy, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return strerror(errno);
    if (offer && !has_digest(fd, offer->sha256)) problem = "it is not the package that the catalogue describes";
    if (problem == NULL) {
        *result = appsign_check(fd, APPSIGN_PACKAGE, by, &content);
        if (*result == APPSIGN_UNREADABLE) problem = strerror(errno);
        if (*result == APPSIGN_BAD) problem = "it was changed after it was signed";
    }
    if (problem == NULL && offer && (*result != APPSIGN_GOOD || memcmp(by->id, offer->key, sizeof(offer->key)) != 0)) {
        problem = "it is not signed with its catalogue's key";
    }
    close(fd);
    if (problem == NULL) problem = unpack(copy, into, name, name_size);
    unlink(copy);
    return problem;
}

/* Bring a package or a folder, or what is offered, into the folder `work`, and read it there. */
static const char *bring(const char *from, const struct catalogue_app *offer, const char *work, struct app_info *app,
                         enum appsign *result, struct appsign_key *by) {
    char name[APP_NAME_MAX], dir[PATH_MAX], real[PATH_MAX], signer[PATH_MAX];
    struct stat st;
    const char *problem = NULL;
    *result = APPSIGN_NONE;
    snprintf(dir, sizeof(dir), "%s/unpack", work);
    if (mkdir(dir, 0700) < 0) return strerror(errno);
    if (offer == NULL && stat(from, &st) < 0) return strerror(errno);
    if (offer == NULL && S_ISDIR(st.st_mode)) {
        if (realpath(from, real) == NULL) return strerror(errno);
        if (snprintf(name, sizeof(name), "%s", strrchr(real, '/') + 1) >= (int)sizeof(name)) return "the folder's name is too long";
        snprintf(dir, sizeof(dir), "%s/unpack/%s", work, name);
        int error = files_copy(real, dir, NULL);
        if (error) return strerror(error);
    } else {
        problem = bring_package(from, offer, work, name, sizeof(name), result, by);
        if (problem) return problem;
        snprintf(dir, sizeof(dir), "%s/unpack/%s", work, name);
    }
    /* What it says about its signer itself is worth nothing. */
    snprintf(signer, sizeof(signer), "%s/" APPS_SIGNER, dir);
    files_delete(signer, NULL);
    if (lstat(signer, &st) == 0) return "it has a file " APPS_SIGNER;
    problem = apps_read(dir, app);
    if (problem) return problem;
    /* Nothing outside the folder may run, or it would not be what was installed. */
    if (strncmp(app->program, app->dir, strlen(app->dir)) != 0 ||
        (app->icon[0] && strncmp(app->icon, app->dir, strlen(app->dir)) != 0)) return "its program is not in its folder";
    if (lstat(app->program, &st) < 0 || !S_ISREG(st.st_mode)) return "its program is not a file";
    if (offer && (strcmp(app->name, offer->app.name) != 0 || strcmp(app->id, offer->app.id) != 0 ||
                  strcmp(app->version, offer->app.version) != 0)) return "it is not the app that the catalogue describes";
    return NULL;
}

const char *look_into(const char *from, struct app_info *app, enum appsign *result, struct appsign_key *by) {
    char work[] = "/tmp/app-XXXXXX";
    if (mkdtemp(work) == NULL) return strerror(errno);
    const char *problem = bring(from, NULL, work, app, result, by);
    files_delete(work, NULL);
    return problem;
}

/* ---- May it be installed? ---------------------------------------------------------------------- */

/* NULL if it may. `there`: an older one is. */
static const char *conflict(const struct app_info *app, bool *there) {
    *there = false;
    for (int i = 0; i < planned_count; i++) {
        if (strcmp(planned[i].app.name, app->name) == 0 || strcmp(planned[i].app.id, app->id) == 0) return "it is there twice";
    }
    for (int i = 0; i < installed_count; i++) {
        const struct app_info *have = &installed[i];
        bool same_name = strcmp(have->name, app->name) == 0, same_id = strcmp(have->id, app->id) == 0;
        if (!same_name && !same_id) continue;
        if (!same_id) return "another app has its name";
        if (!same_name) return "it is installed under another name";
        if (!in_our_folder(have)) return have->own ? "you have it for yourself: remove that first" : "everyone has it already";
        if (apps_compare_versions(app->version, have->version) < 0) return "a newer one is installed: remove that first";
        *there = true;
    }
    return NULL;
}

/* An update has to come from whoever made what is installed. */
static const char *check_signer(const struct app_info *app, enum appsign result, const struct appsign_key *by, bool unsigned_too) {
    const struct app_info *have = installed_one(app->name, NULL);
    uint8_t key[SHA256_SIZE];
    if (have && apps_signer(have, key) && (result != APPSIGN_GOOD || memcmp(by->id, key, sizeof(key)) != 0)) {
        return "the installed one is signed by somebody else: remove that first";
    }
    if (result == APPSIGN_GOOD || unsigned_too) return NULL;
    return result == APPSIGN_STRANGER ? "it is signed by somebody this machine does not know (--unsigned installs it all the same)"
                                      : "it is not signed (--unsigned installs it all the same)";
}

static bool write_signer(const struct app_info *app, const struct appsign_key *by) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/" APPS_SIGNER, app->dir);
    FILE *f = fopen(path, "wxe");
    if (f == NULL) return false;
    for (int i = 0; i < SHA256_SIZE; i++) fprintf(f, "%02x", by->id[i]);
    fprintf(f, "\n");
    return fclose(f) == 0;
}

/* Make one app ready, as part of the change. */
static const char *prepare(struct change *c, const char *from, const struct catalogue_app *offer, bool unsigned_too) {
    struct app_info app;
    struct appsign_key by;
    enum appsign result;
    char place[PATH_MAX], unpacked[PATH_MAX];
    bool there;
    if (planned_count == CHANGE_MOST) return "that is too many apps at once";
    const char *problem = bring(from, offer, c->dir, &app, &result, &by);
    if (problem == NULL) problem = conflict(&app, &there);
    if (problem == NULL) problem = check_signer(&app, result, &by, unsigned_too);
    if (problem) return problem;
    if (result == APPSIGN_GOOD && !write_signer(&app, &by)) return strerror(errno);
    snprintf(unpacked, sizeof(unpacked), "%s/unpack", c->dir);
    if (!change_new_place(c, app.name, place, sizeof(place))) return strerror(ENAMETOOLONG);
    if (rename(app.dir, place) < 0 || rmdir(unpacked) < 0) return strerror(errno);
    planned[planned_count].app = app;
    planned[planned_count++].there = there;
    return change_add(c, there ? CHANGE_REPLACE : CHANGE_INSTALL, app.name);
}

/* ---- What it needs ------------------------------------------------------------------------------- */

/* NULL: it is or will be there. Else what has to come too, or `problem`. */
static const struct catalogue_app *missing(const struct app_info *app, const struct app_need *need, char *problem, size_t size) {
    problem[0] = '\0';
    if (strcmp(need->id, APPS_SYSTEM) == 0) {
        if (!apps_system_has(need)) snprintf(problem, size, "%s needs a newer system (%s)", app->title, need->version);
        return NULL;
    }
    for (int i = 0; i < planned_count; i++) {
        if (strcmp(planned[i].app.id, need->id) != 0) continue;
        if (apps_compare_versions(planned[i].app.version, need->version) < 0) {
            snprintf(problem, size, "%s needs %s %s, and this is %s", app->title, need->id, need->version, planned[i].app.version);
        }
        return NULL;
    }
    for (int i = 0; i < installed_count; i++) {
        /* What everyone uses cannot rely on what only one user has. */
        if (geteuid() == 0 && installed[i].own) continue;
        if (strcmp(installed[i].id, need->id) == 0 && apps_compare_versions(installed[i].version, need->version) >= 0) return NULL;
    }
    const struct catalogue_app *offer = find_offer(NULL, need->id, need->version);
    if (offer == NULL) {
        snprintf(problem, size, "%s needs %s%s%s, which no catalogue has", app->title, need->id, need->version[0] ? " " : "", need->version);
    }
    return offer;
}

static const char *prepare_needs(struct change *c) {
    static char problem[300];
    struct app_need need;
    /* What is added here is looked at later in the same loop. */
    for (int i = 0; i < planned_count; i++) {
        for (const char *list = planned[i].app.needs; apps_next_need(&list, &need) > 0; ) {
            const struct catalogue_app *offer = missing(&planned[i].app, &need, problem, sizeof(problem));
            if (problem[0]) return problem;
            const char *wrong = offer ? prepare(c, NULL, offer, false) : NULL;
            if (wrong) {
                snprintf(problem, sizeof(problem), "%s needs %s: %s", planned[i].app.title, need.id, wrong);
                return problem;
            }
        }
    }
    return NULL;
}

/* ---- Together --------------------------------------------------------------------------------------- */

static int finish(struct change *c, const char *what, const char *problem) {
    if (problem == NULL && (problem = prepare_needs(c)) != NULL) what = "not installed";
    if (problem) {
        change_cancel(c);
        return complain(what, problem);
    }
    if ((problem = change_commit(c)) != NULL) return complain("nothing was changed", problem);
    for (int i = 0; i < planned_count; i++) {
        printf("%s %s %s\n", planned[i].there ? "Updated" : "Installed", planned[i].app.title, planned[i].app.version);
    }
    return 0;
}

int install(char **what, bool unsigned_too) {
    struct change c;
    const char *problem = change_begin(&c);
    if (problem) return complain(what[0], problem);
    installed = apps_installed(&installed_count);
    for (; *what && problem == NULL; what++) {
        const struct catalogue_app *offer = strpbrk(*what, "./") ? NULL : find_offer(*what, NULL, "");
        if (offer == NULL && access(*what, F_OK) < 0) problem = "there is no such package, and no catalogue has it";
        else problem = prepare(&c, *what, offer, unsigned_too);
        if (problem) break;
    }
    return finish(&c, *what, problem);
}

int upgrade(char **names) {
    struct change c;
    const char *problem = change_begin(&c), *what = "upgrade";
    if (problem) return complain(what, problem);
    installed = apps_installed(&installed_count);
    for (char **name = names; *name; name++) {
        const struct app_info *app = installed_one(*name, NULL);
        if (app && in_our_folder(app)) continue;
        change_cancel(&c);
        return complain(*name, app ? "it is everyone's: only root can update it" : "there is no such app");
    }
    look_for_offers();
    for (int i = 0; i < installed_count && problem == NULL; i++) {
        bool wanted = names[0] == NULL;
        for (char **name = names; *name; name++) wanted |= strcmp(*name, installed[i].name) == 0;
        if (!wanted || !in_our_folder(&installed[i])) continue;
        const struct catalogue_app *offer = catalogue_update(&installed[i], offers, offer_count);
        bool taken = false;             /* (another one needed it) */
        for (int k = 0; k < planned_count; k++) taken |= strcmp(planned[k].app.id, installed[i].id) == 0;
        if (offer == NULL || taken) continue;
        what = installed[i].name;
        problem = prepare(&c, NULL, offer, false);
    }
    if (problem == NULL && planned_count == 0) {
        change_cancel(&c);
        printf("Nothing to update\n");
        return 0;
    }
    return finish(&c, what, problem);
}

/* Which installed app needs this one? */
static const struct app_info *needed_by(const struct app_info *app) {
    struct app_need need;
    for (int i = 0; i < installed_count; i++) {
        if (strcmp(installed[i].id, app->id) == 0) continue;
        for (const char *list = installed[i].needs; apps_next_need(&list, &need) > 0; ) {
            if (strcmp(need.id, app->id) == 0) return &installed[i];
        }
    }
    return NULL;
}

int uninstall(const char *name) {
    struct app_info app;
    struct change c;
    char why[100];
    const char *problem = change_begin(&c);
    if (problem) return complain(name, problem);
    installed = apps_installed(&installed_count);
    if (!apps_find(name, &app)) problem = "there is no such app";
    else if (!in_our_folder(&app)) problem = app.own ? "it is not everyone's" : "it is everyone's: only root can remove it";
    const struct app_info *other = problem ? NULL : needed_by(&app);
    if (other) {
        snprintf(why, sizeof(why), "%s needs it", other->title);
        problem = why;
    }
    if (problem == NULL) problem = change_add(&c, CHANGE_REMOVE, app.name);
    if (problem) {
        change_cancel(&c);
        return complain(name, problem);
    }
    if ((problem = change_commit(&c)) != NULL) return complain(name, problem);
    printf("Removed %s\n", app.title);
    return 0;
}
