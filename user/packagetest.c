/* packagetest: signed packages, catalogues, what apps need, and changes that
   are cut off (docs/packages.md). Run as root: it installs its apps from
   /tests/packages in /apps, and puts everything back.
   `packagetest upgrade` is for tests/upgradecrash.py. The first time it upgrades
   two apps, and the power is cut meanwhile. After that it looks: are both old or
   both new? */
#include "libc.h"
#include "apps.h"
#include "catalogue.h"
#include "files.h"

#define FROM   "/tests/packages"
#define WORK   "/tmp/packagetest"
#define CHANGE APPS_DIR "/.change"
#define BEGUN  "/tests/packages/begun"
#define KEY    APPSIGN_KEYS "/test" APPSIGN_KEY_END

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

/* Run a shell command line: its exit code. */
static int run(const char *format, ...) {
    char line[400];
    int status;
    va_list values;
    va_start(values, format);
    vsnprintf(line, sizeof(line), format, values);
    va_end(values);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        execv("/bin/sh", (char *[]){ "sh", "-c", line, NULL });
        _exit(127);
    }
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* `app` with these words fails, and says `why`. */
static bool refused(const char *words, const char *why) {
    int code = run("app %s > " WORK "/said 2>&1", words);
    if (code == 1 && run("grep '%s' " WORK "/said > /dev/null", why) == 0) return true;
    printf("  (app %s: exit code %d)\n", words, code);
    run("cat " WORK "/said");
    return false;
}

static bool make_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (f == NULL) return false;
    fputs(text, f);
    return fclose(f) == 0;
}

/* Is this version of it installed? NULL: is it not there at all? */
static bool has(const char *name, const char *version) {
    struct app_info app;
    if (!apps_find(name, &app)) return version == NULL;
    return version && strcmp(app.version, version) == 0;
}

static bool have(const char *base, const char *tool) {
    return has("testbase", base) && has("testtool", tool);
}

static void remove_all(void) {
    run("app remove testtool > /dev/null 2>&1; app remove testbase > /dev/null 2>&1");
}

/* The place of our source from now on. */
static bool source(const char *place) {
    char line[200];
    snprintf(line, sizeof(line), "test = %s\n", place);
    return make_file(CATALOGUE_SOURCES, line);
}

/* ---- Versions and needs ------------------------------------------------------------- */

static void versions(void) {
    static const char *const rising[] = { "0.9", "1", "1.0", "1.0-beta", "1.0.1", "1.2", "1.9", "1.10", "1.10a", "2", "10.0", "2026.1" };
    bool right = true;
    int n = sizeof(rising) / sizeof(rising[0]);
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < n; k++) {
            int order = apps_compare_versions(rising[i], rising[k]);
            right &= i < k ? order < 0 : i > k ? order > 0 : order == 0;
        }
    }
    check(right && apps_compare_versions("1.02", "1.2") == 0, "versions are compared by their numbers");
    struct app_need need;
    const char *list = " org.a.b 1.2 ,c.d,  inos 1.0";
    right = apps_next_need(&list, &need) == 1 && strcmp(need.id, "org.a.b") == 0 && strcmp(need.version, "1.2") == 0;
    right &= apps_next_need(&list, &need) == 1 && strcmp(need.id, "c.d") == 0 && need.version[0] == '\0';
    right &= apps_next_need(&list, &need) == 1 && strcmp(need.id, APPS_SYSTEM) == 0 && apps_next_need(&list, &need) == 0;
    check(right, "a list of what an app needs");
    static const char *const wrong[] = { "nodot 1.0", "a.b 1 2", ", a.b", "a/b.c 1", "a.b 12345678901234567" };
    right = true;
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        list = wrong[i];
        right &= apps_next_need(&list, &need) == -1;
    }
    check(right, "and what is none");
}

/* ---- Signatures ------------------------------------------------------------------------ */

/* A copy with one byte changed; `at` counts from the end if it is negative. */
static bool spoil(const char *from, const char *to, long at) {
    int c;
    if (run("cp %s %s", from, to) != 0) return false;
    FILE *f = fopen(to, "r+");
    if (f == NULL) return false;
    bool ok = fseek(f, at, at < 0 ? SEEK_END : SEEK_SET) == 0 && (c = fgetc(f)) != EOF &&
              fseek(f, at, at < 0 ? SEEK_END : SEEK_SET) == 0 && fputc(c ^ 0x40, f) != EOF;
    return fclose(f) == 0 && ok;
}

static void signatures(void) {
    check(run("app install " FROM "/v1/testbase.app > /dev/null") == 0 && has("testbase", "1.9"), "a signed package");
    check(run("app info testbase | grep 'Signed by test' > /dev/null") == 0, "app info says who signed it");
    check(refused("install --unsigned " FROM "/unsigned/testbase.app", "somebody else"), "an unsigned one cannot take its place");
    check(refused("install --unsigned " FROM "/stranger/testbase.app", "somebody else"), "nor one that a stranger signed");
    check(run("app pack " APPS_DIR "/testbase " WORK "/again.app && grep app.elf " WORK "/again.app > /dev/null") == 0 &&
          run("grep '[.]signer' " WORK "/again.app > /dev/null") != 0, "packed again, it does not say that it was signed");
    remove_all();

    /* In the archive's head, its files, the signature, and each part of the trailer but the magic and the key. */
    static const long places[] = { 0, 600, 20000, -400, -30, -8, -4 };
    bool right = true;
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        right &= spoil(FROM "/v1/testbase.app", WORK "/bad.app", places[i]) &&
                 refused("install --unsigned " WORK "/bad.app", "changed after it was signed") && has("testbase", NULL);
    }
    check(right, "one byte changed, wherever: refused, with --unsigned too");
    check(refused("install " FROM "/unsigned/testbase.app", "not signed"), "an unsigned package: refused");
    check(refused("install " FROM "/stranger/testbase.app", "does not know"), "a stranger's: refused");
    check(spoil(FROM "/v1/testbase.app", WORK "/bad.app", -24) && refused("install " WORK "/bad.app", "not signed"),
          "without the mark of a signature it is not signed");
    check(refused("install --unsigned " FROM "/v1/index", "not a package"), "a signed catalogue is no package");
    check(run("app install --unsigned " FROM "/stranger/testbase.app > /dev/null") == 0 && has("testbase", "3.0") &&
          run("app info testbase | grep 'Not signed' > /dev/null") == 0, "--unsigned installs a stranger's, as not signed");
    remove_all();
    check(rename(KEY, KEY ".off") == 0 && refused("install " FROM "/v1/testbase.app", "does not know"), "without its key: refused");
    rename(KEY ".off", KEY);
}

/* ---- Catalogues and needs ------------------------------------------------------------------ */

static void catalogues(void) {
    source(FROM "/v1");
    check(run("app available | grep 'testtool .* 1.0 .* test ' > /dev/null") == 0, "what a catalogue has");
    check(refused("install testlonely", "org.inos.test.nowhere, which no catalogue has") && have(NULL, NULL),
          "what an app needs is nowhere: nothing is installed");
    check(refused("install testfuture", "a newer system"), "it needs a newer inos");
    check(refused("install nosuchapp", "no catalogue has it"), "no such app");
    check(run("app install testtool > /dev/null") == 0 && have("1.9", "1.0"), "an app comes with what it needs");
    check(refused("remove testbase", "Testtool needs it") && have("1.9", "1.0"), "what is needed stays");
    check(run("app upgrade | grep 'Nothing to update' > /dev/null") == 0, "nothing is newer yet");

    /* A program that runs while its app is replaced. */
    int in[2], out[2];
    char text[16] = "";
    pipe(in);
    pipe(out);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[1]);
        close(out[0]);
        execv("/bin/app", (char *[]){ "app", "run", "testbase", NULL });
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    write(in[1], "one ", 4);
    usleep(500000);

    source(FROM "/v2");
    check(refused("upgrade testbas", "no such app"), "upgrade an app that is not there");
    check(run("app upgrade > " WORK "/said") == 0 && have("1.10", "2.0") && run("grep 'Updated Testbase 1.10' " WORK "/said > /dev/null") == 0,
          "an upgrade, of both");
    run("cp " FROM "/v1/testbase.app " APPS_DIR "/.fill; sync; rm " APPS_DIR "/.fill");     /* takes free blocks */
    write(in[1], "two", 3);
    close(in[1]);
    memset(text, 0, sizeof(text));
    int status = -1;
    size_t length = 0;
    for (ssize_t n; length + 1 < sizeof(text) && (n = read(out[0], text + length, sizeof(text) - 1 - length)) > 0; ) length += (size_t)n;
    bool ran = strcmp(text, "one two") == 0;
    close(out[0]);
    check(waitpid(pid, &status, 0) == pid && status == 0 && ran, "the program that ran meanwhile goes on");

    check(refused("install " FROM "/v1/testbase.app", "a newer one is installed"), "no way back to an older one");
    source(FROM "/old");
    check(refused("refresh", "older than the one we have"), "an index that is older than the last: refused");
    check(run("app available 2> /dev/null | grep 'testtool .* 2.0 .* installed' > /dev/null") == 0, "and the last one stays");
    source(FROM "/expired");
    check(refused("refresh", "out of date"), "one that has expired");
    source(FROM "/nowhere");
    check(refused("refresh", "No such file"), "one that is not there");
    remove_all();

    run("cp -r " FROM "/v2 " WORK "/place");
    source(WORK "/place");
    spoil(FROM "/v2/index", WORK "/place/index", 60);
    check(refused("refresh", "damaged"), "one that was changed");
    spoil(FROM "/v2/index", WORK "/place/index", -16);
    check(refused("refresh", "another key"), "one with another key");
    run("cp " FROM "/v2/index " WORK "/place/index; cp " FROM "/v1/testbase.app " WORK "/place/testbase.app");
    check(refused("install testbase", "bigger than it should\\|not the package") && has("testbase", NULL),
          "an older package in the place of the new one: refused");

    /* The same over the network, from this machine's own web server. */
    run("cp -r " FROM "/v2 /www/packagetest; service start httpd > /dev/null 2>&1; sleep 1");
    source("http://localhost/packagetest/");
    check(run("app install testtool > /dev/null") == 0 && have("1.10", "2.0"), "from a web server");
    remove_all();
    source("http://localhost/nosuch");
    check(refused("refresh", "does not have it"), "a web server that does not have it");
    run("service stop httpd > /dev/null 2>&1");
    source("http://localhost:81/x");
    check(refused("refresh", "does not answer"), "and one that is not there");
    source("ftp://localhost/x");
    check(refused("refresh", "neither a folder nor"), "another kind of address");
    files_delete("/www/packagetest", NULL);
}

/* ---- Cut off ------------------------------------------------------------------------------------ */

#define STEPS 4                         /* renames in an upgrade of two apps */

/* Both apps are old, and a change that makes them new was cut off after `done` renames. */
static bool cut_off(const char *plan, int done) {
    static const char *const steps[STEPS][2] = {
        { APPS_DIR "/testbase", CHANGE "/old/testbase" }, { CHANGE "/new/testbase", APPS_DIR "/testbase" },
        { APPS_DIR "/testtool", CHANGE "/old/testtool" }, { CHANGE "/new/testtool", APPS_DIR "/testtool" },
    };
    char path[64];
    if (run("rm -rf " APPS_DIR "/testbase " APPS_DIR "/testtool " CHANGE " && mkdir " CHANGE " " CHANGE "/new " CHANGE "/old && "
            "cp -r " WORK "/v1/testbase " WORK "/v1/testtool " APPS_DIR " && cp -r " WORK "/v2/testbase " WORK "/v2/testtool " CHANGE "/new") != 0) return false;
    snprintf(path, sizeof(path), CHANGE "/%s", plan);
    if (!make_file(path, "replace testbase\nreplace testtool\nend\n")) return false;
    for (int i = 0; i < done; i++) if (rename(steps[i][0], steps[i][1]) < 0) return false;
    return true;
}

static void changes(void) {
    source(FROM "/v2");
    /* Both versions of both, as folders. */
    bool ready = mkdir(WORK "/v1", 0755) == 0 && mkdir(WORK "/v2", 0755) == 0;
    ready = ready && run("app install " FROM "/v1/testbase.app " FROM "/v1/testtool.app > /dev/null && cp -r " APPS_DIR "/testbase " APPS_DIR "/testtool " WORK "/v1") == 0;
    ready = ready && run("app upgrade > /dev/null && cp -r " APPS_DIR "/testbase " APPS_DIR "/testtool " WORK "/v2") == 0 && have("1.10", "2.0");
    check(ready, "two apps, and both versions of them");
    bool on = true, back = true;
    for (int done = 0; done <= STEPS; done++) {
        on &= cut_off("plan", done) && run("app recover 2> /dev/null") == 0 && have("1.10", "2.0") && access(CHANGE, F_OK) < 0;
        back &= cut_off("undo", done) && run("app recover 2> /dev/null") == 0 && have("1.9", "1.0") && access(CHANGE, F_OK) < 0;
    }
    check(on, "a change that was cut off, wherever: finished");
    check(back, "one that was being undone, wherever: undone");
    check(cut_off("plan.part", 0) && run("app recover") == 0 && have("1.9", "1.0") && access(CHANGE, F_OK) < 0, "one that had not begun: forgotten");
    check(cut_off("plan", 1) && run("app upgrade > /dev/null 2>&1") == 0 && have("1.10", "2.0"), "the next change ends it too");
    check(cut_off("plan", 0) && make_file(CHANGE "/plan", "replace testbase\nreplace te") && refused("recover", "damaged plan") &&
          have("1.9", "1.0"), "half a plan: nothing is done");
    check(cut_off("plan", 0) && make_file(CHANGE "/plan", "remove ../etc\nend\n") && refused("recover", "damaged plan"),
          "a plan with a path in it: nothing is done");
    files_delete(CHANGE, NULL);

    /* One at a time. */
    int mine = channel_listen("/apps-0");
    pid_t pid = fork();
    if (pid == 0) {
        close(mine);
        _exit(run("app upgrade > /dev/null 2>&1"));
    }
    usleep(700000);
    bool waited = have("1.9", "1.0");
    int status = -1;
    close(mine);
    waitpid(pid, &status, 0);
    check(mine >= 0 && waited && status == 0 && have("1.10", "2.0"), "a change waits for the one before it");
    remove_all();
    check(have(NULL, NULL), "remove them");
}

/* What was put aside before this boot is gone. */
static bool any_old(void) {
    bool any = false;
    DIR *d = opendir(APPS_DIR);
    for (struct dirent *e; d && (e = readdir(d)) != NULL; ) any |= strncmp(e->d_name, ".old-", 5) == 0;
    if (d) closedir(d);
    return any;
}

static int upgrade_and_look(void) {
    if (access(BEGUN, F_OK) < 0) {
        make_file(BEGUN, "");
        sync();
        int code = run("app upgrade");
        sync();
        if (code == 0 && have("1.10", "2.0")) printf("packagetest: the apps are new\n");
        return code;
    }
    for (int i = 0; i < 100 && access(CHANGE, F_OK) == 0; i++) usleep(100000);      /* init runs app recover */
    bool old = have("1.9", "1.0"), new = have("1.10", "2.0");
    check(old || new, "all old, or all new");
    check(access(CHANGE, F_OK) < 0, "nothing is left half done");
    check(run("app run testbase /etc/passwd > /dev/null && app run testtool /etc/passwd > /dev/null") == 0, "both run");
    printf("packagetest: the apps are %s\n", old ? "old" : new ? "new" : "MIXED");
    check(run("app upgrade > /dev/null") == 0 && have("1.10", "2.0"), "and can be upgraded");
    return failed ? 1 : 0;
}

int main(int argc, char **argv) {
    if (geteuid() != 0) {
        printf("packagetest: run it as root\n");
        return 1;
    }
    umask(022);
    if (argc > 1 && strcmp(argv[1], "upgrade") == 0) return upgrade_and_look();
    files_delete(WORK, NULL);
    mkdir(WORK, 0755);
    remove_all();
    files_delete(APPS_DIR "/" CATALOGUE_KEPT "/test", NULL);
    run("cp " CATALOGUE_SOURCES " " WORK "/sources; cp " FROM "/test.pub " KEY);
    printf("Versions:\n");
    versions();
    printf("Signatures:\n");
    signatures();
    printf("Catalogues:\n");
    catalogues();
    printf("Changes that are cut off:\n");
    changes();
    check(any_old(), "what was replaced stays until the machine starts again");
    run("cp " WORK "/sources " CATALOGUE_SOURCES "; rm " KEY);
    files_delete(APPS_DIR "/" CATALOGUE_KEPT "/test", NULL);
    files_delete(WORK, NULL);
    printf("packagetest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
