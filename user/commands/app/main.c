/* app: the apps on this machine (docs/apps.md, docs/packages.md): list them,
   start them, and install, update and remove them. A package is a tar archive
   of an app's folder, so `tar --format=ustar -cf NAME.app NAME` on another machine
   makes one too.

   Root installs for everyone, in /apps; anyone else for themselves, in .apps
   in their home directory. */
#include "app.h"

static const char usage[] =
    "Usage: app list                      what is installed\n"
    "       app available                 what the catalogues have\n"
    "       app info NAME|PACKAGE|FOLDER  what it is, what it may do, who signed it\n"
    "       app run NAME [ARGUMENTS]      start it, with its permissions only\n"
    "       app open FILE                 start the app for this file\n"
    "       app install [--unsigned] NAME|PACKAGE|FOLDER...\n"
    "                                     with what they need; as root for everyone\n"
    "       app upgrade [NAME...]         put newer versions in the place of old ones\n"
    "       app remove NAME\n"
    "       app refresh                   fetch the catalogues again\n"
    "       app recover                   finish a change that was cut off\n"
    "       app pack FOLDER PACKAGE       make a package\n";

int complain(const char *what, const char *why) {
    fprintf(stderr, "app: %s: %s\n", what, why);
    return 1;
}

/* ---- What it is ------------------------------------------------------------------- */

static int list(void) {
    int count;
    struct app_info *all = apps_installed(&count);
    for (int i = 0; i < count; i++) {
        printf("%-16s %-10s %s%s\n", all[i].name, all[i].version, all[i].title, all[i].own ? " (only yours)" : "");
    }
    free(all);
    return 0;
}

static void show(const struct app_info *app, enum appsign result, const struct appsign_key *by) {
    char text[1200], signer[80];
    apps_describe(app, text, sizeof(text));
    apps_describe_signer(result, by, signer, sizeof(signer));
    printf("%s%s", text, signer);
}

static int info(const char *what) {
    struct app_info app;
    struct appsign_key by;
    uint8_t id[SHA256_SIZE];
    enum appsign result = APPSIGN_NONE;
    if (apps_find(what, &app)) {
        if (apps_signer(&app, id)) result = appsign_find(id, sizeof(id), &by) ? APPSIGN_GOOD : APPSIGN_STRANGER;
    } else if (access(what, F_OK) < 0) {
        const struct catalogue_app *offer = strpbrk(what, "./") ? NULL : offered(what);
        if (offer == NULL) return complain(what, "there is no such app or package");
        if (appsign_find(offer->key, sizeof(offer->key), &by)) result = APPSIGN_GOOD;
        app = offer->app;
    } else {
        const char *problem = look_into(what, &app, &result, &by);
        if (problem) return complain(what, problem);
    }
    show(&app, result, &by);
    return 0;
}

/* ---- Starting -------------------------------------------------------------------------- */

/* Become the app. It gets exactly the permissions in its manifest: the rest
   is given up when the program changes. */
static int run(const struct app_info *app, char **arguments) {
    int count = 0;
    while (arguments[count]) count++;
    char **argv = calloc((size_t)count + 2, sizeof(*argv));
    if (argv == NULL) return complain(app->name, strerror(errno));
    argv[0] = (char *)app->program;
    for (int i = 0; i < count; i++) argv[i + 1] = arguments[i];
    const char *failed = app->name;
    /* It returns what is given up already: something, if an app started us. */
    if (deny(app->denied, DENY_AT_EXEC) >= 0) {
        execv(app->program, argv);
        failed = app->program;
    }
    int result = complain(failed, strerror(errno));
    free(argv);
    return result;
}

static int open_file(const char *file) {
    struct app_info app;
    char path[PATH_MAX];
    if (realpath(file, path) == NULL) return complain(file, strerror(errno));
    if (!apps_for_file(path, &app)) return complain(file, "no app opens this");
    return run(&app, (char *[]){ path, NULL });
}

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "";
    struct app_info app;
    umask(022);
    if (argc == 2 && strcmp(what, "list") == 0) return list();
    if (argc == 2 && strcmp(what, "available") == 0) return available();
    if (argc == 3 && strcmp(what, "info") == 0) return info(argv[2]);
    if (argc >= 3 && strcmp(what, "run") == 0) {
        return apps_find(argv[2], &app) ? run(&app, argv + 3) : complain(argv[2], "there is no such app");
    }
    if (argc == 3 && strcmp(what, "open") == 0) return open_file(argv[2]);
    if (argc >= 3 && strcmp(what, "install") == 0) {
        bool unsigned_too = strcmp(argv[2], "--unsigned") == 0;
        if (argc > 2 + unsigned_too) return install(argv + 2 + unsigned_too, unsigned_too);
    }
    if (argc >= 2 && strcmp(what, "upgrade") == 0) return upgrade(argv + 2);
    if (argc == 3 && strcmp(what, "remove") == 0) return uninstall(argv[2]);
    if (argc == 2 && strcmp(what, "refresh") == 0) return refresh();
    if (argc == 2 && strcmp(what, "recover") == 0) {
        const char *problem = change_recover();
        return problem ? complain("recover", problem) : 0;
    }
    if (argc == 4 && strcmp(what, "pack") == 0) return pack(argv[2], argv[3]);
    fputs(usage, stderr);
    return 2;
}
