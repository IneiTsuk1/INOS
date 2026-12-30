/* apptest: apps (docs/apps.md): what a program gives up with deny, manifests,
   packages, and `app`. Run as root: a child becomes the guest user.
   `apptest desktop`: what the desktop refuses an app; the desktop must run. */
#include "libc.h"
#include "apps.h"
#include "audio.h"
#include "display_protocol.h"
#include "files.h"
#include "picture.h"
#include "power.h"
#include "settings.h"

#define WORK "/tmp/apptest"

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

static bool failed_with(int result, int e) {
    return result < 0 && errno == e;
}

/* The checks in a child of its own: what it gives up, it gives up for good. */
static void apart(void (*checks)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    int status = 0;
    if (pid == 0) {
        passed = failed = 0;
        checks();
        fflush(stdout);
        _exit(failed ? 1 : 0);
    }
    waitpid(pid, &status, 0);
    check(pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0, "all of those");
}

static bool make_file(const char *path, const char *text, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && fchmod(fd, mode) == 0;
    if (fd >= 0) close(fd);
    return ok;
}

/* Run a program with a shell command line: its exit code. */
static int run(const char *line) {
    int status;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        execv("/bin/sh", (char *[]){ "sh", "-c", (char *)line, NULL });
        _exit(127);
    }
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* ---- Giving up rights ------------------------------------------------------------ */

static void files_only_read(void) {
    check(deny(DENY_WRITE, 0) == DENY_WRITE, "give up writing");
    int fd = open(WORK "/private", O_RDONLY);
    check(fd >= 0, "our own private file can still be read");
    close(fd);
    check(failed_with(open(WORK "/private", O_WRONLY), EACCES), "but not written");
    check(failed_with(open(WORK "/new", O_WRONLY | O_CREAT, 0644), EACCES), "no new file");
    check(failed_with(unlink(WORK "/private"), EACCES), "nor delete one");
    check(failed_with(rename(WORK "/private", WORK "/p"), EACCES), "nor rename one");
    check(failed_with(chmod(WORK "/private", 0666), EPERM), "nor open it to everyone");
    check(failed_with(chown(WORK "/private", 1000, 1000), EPERM), "nor change its owner");
    fd = open(WORK "/open", O_WRONLY);
    check(fd >= 0, "what everyone may write, it may");
    close(fd);
}

static void files_not_at_all(void) {
    check(deny(DENY_READ | DENY_WRITE, 0) == (DENY_READ | DENY_WRITE), "give up reading and writing");
    check(failed_with(open(WORK "/private", O_RDONLY), EACCES), "our own private file is closed");
    check(failed_with(access(WORK "/private", R_OK), EACCES), "access() says so too");
    int fd = open("/etc/passwd", O_RDONLY);
    check(fd >= 0, "what everyone may read, it may");
    close(fd);
    check(deny(0, 0) == (DENY_READ | DENY_WRITE), "there is no way back");
    check(failed_with(shm_open("/apptest", O_RDONLY, 0), EACCES), "nor our own shared memory by its name");
    check(failed_with(shm_unlink("/apptest"), EACCES), "and its name stays");
    fd = shm_open("/apptest-new", O_RDWR | O_CREAT | O_EXCL, 0600);
    check(fd >= 0 && shm_unlink("/apptest-new") == 0, "but it can make some, for its windows");
    close(fd);
}

static void the_rest(void) {
    int parent = getppid();
    check(failed_with(deny(DENY_ALL + 1, 0), EINVAL) && failed_with(deny(1, 2), EINVAL), "bits that do not exist: EINVAL");
    check(deny(DENY_ALL & ~(DENY_READ | DENY_WRITE), 0) == (DENY_ALL & ~(DENY_READ | DENY_WRITE)), "give up all but files");
    check(failed_with(socket(SOCKET_TCP), EPERM), "no sockets");
    check(failed_with(open("/dev/audio", O_WRONLY), EACCES) || errno == ENOENT, "no sound");
    check(failed_with(open("/dev/volume", O_WRONLY), EACCES) || errno == ENOENT, "and it cannot make others silent");
    check(audio_open(AUDIO_PLAY, 48000, 2) < 0 && errno == EACCES, "nor as a stream");
    check(audio_open(AUDIO_RECORD, 48000, 1) < 0 && errno == EACCES, "and it cannot listen");
    check(open("/dev/volume", O_RDONLY) >= 0 || errno == ENOENT, "only see how loud it is");
    check(kill(parent, 0) < 0, "no signals to other programs of ours");
    pid_t child = fork();
    if (child == 0) {
        execv("/bin/true", (char *[]){ "true", NULL });
        _exit(errno == EPERM ? 7 : 8);
    }
    int status = 0;
    check(child > 0 && waitpid(child, &status, 0) == child && WEXITSTATUS(status) == 7, "no other programs");
    struct spawn_request r = { "/bin/true", "", { -1, -1, -1 }, 0 };
    check(failed_with(spawn(&r), EPERM), "not with spawn either");
    child = fork();
    if (child == 0) for (;;) pause();
    check(kill(child, SIGKILL) == 0 && waitpid(child, &status, 0) == child, "but it may end its own children");
}

static void an_app_starts_another(void) {
    deny(DENY_NETWORK, 0);
    check(run("app run calculator 2*21 | grep 42 > /dev/null") == 0, "an app that gave up something can start another app");
}

static void at_exec(void) {
    check(deny(DENY_WRITE, DENY_AT_EXEC) == 0, "ask for it at the next execve: not yet");
    int fd = open(WORK "/private", O_WRONLY);
    check(fd >= 0, "until then nothing changes");
    close(fd);
    check(run("cat " WORK "/private > /dev/null && ! echo x > " WORK "/private 2> /dev/null") == 0, "the next program has it");
}

/* ---- Apps ------------------------------------------------------------------------------ */

static const char good[] = "id = org.inos.apptest\nname = App Test\nversion = 1.0\nprogram = app.elf\npermissions = files-read\n"
                           "opens = .apptest\n";

static const char *manifest_problem(const char *text, struct app_info *app) {
    mkdir(WORK "/probe", 0755);
    make_file(WORK "/probe/app.elf", "x", 0755);
    make_file(WORK "/probe/manifest", text, 0644);
    return apps_read(WORK "/probe", app);
}

static void manifests(void) {
    struct app_info app;
    check(manifest_problem(good, &app) == NULL && strcmp(app.name, "probe") == 0 && strcmp(app.title, "App Test") == 0 &&
          app.denied == (DENY_ALL & ~DENY_READ), "a manifest is read");
    check(manifest_problem("name = X\nversion = 1\nprogram = app.elf\n", &app) != NULL, "no id: refused");
    check(manifest_problem("id = a.b\nname = X\nversion = 1\nprogram = ../../../bin/sh\n", &app) != NULL, "a program outside its folder: refused");
    check(manifest_problem("id = a.b\nname = X\nversion = 1\nprogram = /bin/sh\n", &app) != NULL, "one in /bin, for an app outside /apps: refused");
    check(manifest_problem("id = a.b\nname = X\nversion = 1\nprogram = app.elf\npermissions = fly\n", &app) != NULL, "an unknown permission: refused");
    check(manifest_problem("id = a.b\nname = X\nversion = 1\nprogram = app.elf\ncolour = red\n", &app) == NULL, "an unknown key: ignored");
    check(manifest_problem("id = a.b\nname = X\nversion = 1\nprogram = app.elf\n", &app) == NULL && app.denied == DENY_ALL, "no permissions asked: none");
    check(apps_find("filemanager", &app) && app.denied == 0 && apps_find("texteditor", &app) && app.denied == (DENY_ALL & ~3), "the system's own apps");
    check(apps_for_file("/etc", &app) && strcmp(app.name, "filemanager") == 0, "folders open in Files");
    check(apps_for_file("/etc/passwd", &app) && strcmp(app.name, "texteditor") == 0, "text opens in the Text Editor");
    check(!apps_for_file("/bin/sh", &app), "a program opens in nothing");
}

/* Which app opens what, with a home directory of its own for the choices. */
static void defaults(void) {
    struct app_info app, *all;
    char kinds[40][APP_KIND_MAX], kind[APP_KIND_MAX];
    int count, has_html = 0;
    setenv("HOME", WORK, 1);
    make_file(WORK "/page.HTML", "<p>text</p>\n", 0644);
    make_file(WORK "/other.zzz", "text\n", 0644);
    apps_kind(WORK "/page.HTML", kind);
    check(strcmp(kind, ".html") == 0, "a kind is the ending, in small letters");
    apps_kind("/etc", kind);
    check(strcmp(kind, "folder") == 0, "or a folder");
    all = apps_installed(&count);
    int n = apps_kinds(all, count, kinds, 40);
    for (int i = 0; i < n; i++) if (strcmp(kinds[i], ".html") == 0) has_html++;
    check(n > 2 && strcmp(kinds[0], "folder") == 0 && strcmp(kinds[1], "text") == 0 && has_html == 1, "each kind that apps open, once");
    free(all);
    check(!apps_chosen(".html", &app) && apps_for_file(WORK "/page.HTML", &app) && strcmp(app.name, "browser") == 0, "no choice yet: the browser");
    check(apps_choose(".html", "texteditor") == 0 && apps_for_file(WORK "/page.HTML", &app) && strcmp(app.name, "texteditor") == 0,
          "the user's choice comes first");
    check(apps_choose("text", "browser") == 0 && apps_for_file(WORK "/other.zzz", &app) && strcmp(app.name, "texteditor") == 0,
          "but not for an app that does not open such files");
    check(!apps_for_file("/bin/sh", &app), "which does not make a program text");
    check(apps_choose(".html", "not-there") == 0 && apps_for_file(WORK "/page.HTML", &app) && strcmp(app.name, "browser") == 0,
          "an app that is not there is no choice");
    check(apps_choose(".html", NULL) == 0 && !apps_chosen(".html", &app) && apps_chosen("text", &app), "a choice can be taken back");
    check(failed_with(apps_choose(".a = b", "browser"), EINVAL) && failed_with(apps_choose(".html", "a\nb"), EINVAL), "and holds nothing strange");
}

static bool cut_short(const char *from, const char *to, size_t length) {
    char part[1024];
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    bool ok = length <= sizeof(part) && in >= 0 && out >= 0 && read(in, part, length) == (ssize_t)length &&
              write(out, part, length) == (ssize_t)length;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    return ok;
}

/* As the guest, with an app of its own: a script would need /bin/sh, so its
   program is a copy of /bin/cat, with the right to read files. */
static void packages(void) {
    struct app_info app;
    if (setgid(1000) != 0 || setuid(1000) != 0) check(false, "become guest");
    setenv("HOME", "/home/guest", 1);
    umask(022);
    check(run("mkdir -p " WORK "/g/hello && cp /bin/cat " WORK "/g/hello/app.elf") == 0 && chmod(WORK "/g/hello/app.elf", 0755) == 0 &&
          make_file(WORK "/g/hello/manifest", good, 0644), "make an app");
    pid_t child = fork();
    if (child == 0) {
        deny(DENY_SOUND, 0);
        _exit(run("{ echo guest; echo other-one; echo other-one; } | passwd > /dev/null 2>&1") == 0);
    }
    int status = 0;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "a set-user-id program gives no rights to one that gave some up");
    make_file("/home/guest/secret", "mine\n", 0600);
    check(run("app pack " WORK "/g/hello " WORK "/g/hello.app") == 0, "pack it");
    check(run("app info " WORK "/g/hello.app | grep org.inos.apptest > /dev/null") == 0, "look at the package");
    check(run("app install " WORK "/g/hello.app 2> /dev/null") != 0 && !apps_find("hello", &app), "nobody signed it: refused");
    check(run("app install --unsigned " WORK "/g/hello.app") == 0 && apps_find("hello", &app) && app.own, "the guest installs it for itself");
    check(run("app list | grep 'only yours' > /dev/null") == 0, "it is in the list");
    check(run("app run hello /home/guest/secret | grep mine > /dev/null") == 0, "it runs, and may read");
    check(run("! app run hello < /dev/null > /dev/null 2> /dev/null; app open " WORK "/g/x.apptest 2> /dev/null") != 0, "no such file to open");
    check(make_file(WORK "/g/x.apptest", "opened\n", 0644) &&
          run("app open " WORK "/g/x.apptest | grep opened > /dev/null") == 0, "it opens its kind of file");

    char less[sizeof(good)], *word;             /* an update, without the permission */
    strcpy(less, good);
    word = strstr(less, "files-read");
    memset(word, ' ', 10);
    memcpy(strstr(less, "1.0"), "1.1", 3);
    make_file(WORK "/g/hello/manifest", less, 0644);
    check(run("app install --unsigned " WORK "/g/hello | grep Updated > /dev/null") == 0, "an update, from a folder");
    check(run("app run hello /home/guest/secret > /dev/null 2>&1") != 0, "without the permission it may not read");
    check(run("app remove texteditor 2> /dev/null") != 0, "the guest cannot remove everyone's apps");

    check(run("cp -r " WORK "/g/hello " WORK "/g/other && app install --unsigned " WORK "/g/other 2> /dev/null") != 0, "the same app under another name: refused");
    check(run("cp -r " WORK "/g/hello " WORK "/g/texteditor && app install --unsigned " WORK "/g/texteditor 2> /dev/null") != 0, "another app's name: refused");
    check(cut_short(WORK "/g/hello.app", WORK "/g/cut.app", 700) && run("app install --unsigned " WORK "/g/cut.app 2> /dev/null") != 0, "half a package: refused");
    check(run("app install --unsigned /etc/passwd 2> /dev/null") != 0, "not a package: refused");
    check(run("app run hello /etc/passwd > /dev/null") == 0, "and the installed one is still whole");
    check(run("app remove hello > /dev/null") == 0 && !apps_find("hello", &app), "remove it");
    check(run("ls -a /home/guest/.apps | grep -E 'change|hello' > /dev/null") != 0, "only what was put aside stays, until the next start");
    files_delete("/home/guest/.apps", NULL);
    unlink("/home/guest/secret");
}

/* An archive that tries to write outside its folder. */
static void bad_paths(void) {
    static const char *const names[] = { "../evil", "/tmp/evil", "x/../../evil", "x//evil", "x/./evil" };
    bool refused = true;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        unsigned char h[512] = { 0 };
        unsigned sum = 8 * ' ';
        strcpy((char *)h, names[i]);
        strcpy((char *)h + 100, "0000644");
        strcpy((char *)h + 124, "00000000000");
        h[156] = '0';
        memcpy(h + 257, "ustar\00000", 8);
        for (int j = 0; j < 512; j++) sum += h[j];
        snprintf((char *)h + 148, 8, "%06o", sum);
        FILE *f = fopen(WORK "/evil.app", "w");
        if (f == NULL) refused = false;
        else {
            fwrite(h, 1, 512, f);
            memset(h, 0, 512);
            fwrite(h, 1, 512, f);
            fclose(f);
        }
        refused &= run("app info " WORK "/evil.app 2>&1 | grep 'wrong place' > /dev/null") == 0;
    }
    check(refused && access("/tmp/evil", F_OK) < 0, "a package with paths out of its folder: refused");
}

/* ---- Pictures ----------------------------------------------------------------------------- */

static void pictures(void) {
    /* 9 x 7, interlaced: red is x * 28, green y * 36, blue x * y * 4, alpha 255 - x. */
    static const uint8_t png[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x09,
        0x00, 0x00, 0x00, 0x07, 0x08, 0x06, 0x00, 0x00, 0x01, 0xAD, 0x9C, 0x57, 0xF6, 0x00, 0x00, 0x00, 0x72, 0x49, 0x44, 0x41,
        0x54, 0x78, 0xDA, 0x7D, 0xCC, 0x21, 0x0E, 0x83, 0x50, 0x10, 0x84, 0xE1, 0x7F, 0x92, 0x0A, 0x44, 0x05, 0xA2, 0x02, 0xB1,
        0x02, 0xD1, 0x03, 0x54, 0x22, 0x91, 0x1C, 0x06, 0xC1, 0x51, 0xDE, 0x61, 0x38, 0x0C, 0x92, 0x63, 0x34, 0x29, 0xF0, 0x78,
        0x8B, 0xA0, 0x60, 0x9E, 0xF8, 0x92, 0xC9, 0x64, 0x76, 0x05, 0xC4, 0x19, 0xBE, 0x1A, 0xE0, 0x27, 0x02, 0x71, 0xA0, 0x5D,
        0x9C, 0x1A, 0x58, 0x53, 0x9B, 0x42, 0xA8, 0xD7, 0xA3, 0xA1, 0x23, 0x36, 0x94, 0xDB, 0x95, 0x98, 0xBC, 0xFC, 0x6C, 0x57,
        0x32, 0x48, 0xE1, 0x4F, 0xD6, 0x15, 0xF7, 0x33, 0x0B, 0x1E, 0xEA, 0x93, 0x6C, 0xAA, 0xEE, 0x3F, 0x78, 0x13, 0x8D, 0x47,
        0x96, 0xE8, 0x7D, 0xF4, 0xCC, 0x12, 0xA3, 0x8F, 0x5E, 0x59, 0x3B, 0x28, 0x9A, 0x53, 0x11, 0xB8, 0x83, 0x59, 0x37, 0x00,
        0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
    };
    struct canvas c = { 0 };
    bool right = picture_decode(png, sizeof(png), &c) == NULL && c.width == 9 && c.height == 7;
    for (uint32_t i = 0; right && i < 9 * 7; i++) {
        uint32_t x = i % 9, y = i / 9;
        right = c.pixels[i] == ((255 - x) << 24 | x * 28 << 16 | y * 36 << 8 | x * y * 4);
    }
    free(c.pixels);
    check(right, "a PNG picture is read");
    int taken = 0;
    for (size_t i = 0; i < sizeof(png); i++) {          /* one byte wrong, or cut off there */
        uint8_t copy[sizeof(png)];
        memcpy(copy, png, sizeof(png));
        copy[i] ^= 0x55;
        c = (struct canvas){ 0 };
        if (picture_decode(copy, sizeof(copy), &c) == NULL && (c.width != 9 || c.height != 7)) taken++;
        free(c.pixels);
        if (picture_decode(png, i, &c) == NULL) taken++;
    }
    check(taken == 0, "damaged ones are refused");
}

/* ---- The desktop ------------------------------------------------------------------------- */

static int ask_for_list(void) {
    struct display_message m = { .type = DISPLAY_LIST };
    int s = channel_connect(DISPLAY_CHANNEL);
    if (s < 0 || channel_send(s, &m, sizeof(m), -1) < 0) return -1;
    while (channel_receive(s, &m, sizeof(m), NULL) > 0) {
        if (m.type != DISPLAY_DONE) continue;
        close(s);
        return m.error;
    }
    close(s);
    return -1;
}

/* An app without any permission, whose program is this one: `apptest as-an-app`
   runs in it. */
#define APP_FOLDER "/apps/apptest"

static void as_an_app(void) {
    char value[APP_SETTING_MAX], text[APP_SETTING_MAX + 1];
    struct display_message m = { .type = DISPLAY_SETTING, .key = SETTING_SET };
    check(deny(0, 0) == DENY_ALL, "it has no permission");
    check(!app_setting_get("size", value, sizeof(value)) && errno == ENOENT && value[0] == '\0', "a setting that was never set");
    check(app_setting_set("size", "12") == 0 && app_setting_get("size", value, sizeof(value)) && strcmp(value, "12") == 0, "set one");
    check(app_setting_set("last.file", "/a b/c = d # e") == 0 && app_setting_get("last.file", value, sizeof(value)) &&
          strcmp(value, "/a b/c = d # e") == 0, "another, with all kinds of characters");
    check(app_setting_set("size", "14") == 0 && app_setting_get("size", value, sizeof(value)) && strcmp(value, "14") == 0, "change it");
    check(app_setting_set("size", NULL) == 0 && !app_setting_get("size", value, sizeof(value)), "forget it");
    memset(text, 'x', sizeof(text));
    text[APP_SETTING_MAX - 1] = '\0';
    check(app_setting_set("long", text) == 0 && app_setting_get("long", value, sizeof(value)) && strcmp(value, text) == 0, "as long as can be");
    text[APP_SETTING_MAX - 1] = 'x';
    text[APP_SETTING_MAX] = '\0';
    check(app_setting_set("long", text) < 0 && errno == EINVAL, "longer: refused");
    check(app_setting_set("", "x") < 0 && app_setting_set("a = b", "x") < 0 && app_setting_set("../x", "x") < 0 && errno == EINVAL,
          "bad names: refused");
    check(app_setting_set("two", "x\nother = y") < 0 && errno == EINVAL && app_setting_set("two", " x") < 0 && errno == EINVAL, "bad values: refused");
    memset(m.text, 'n', sizeof(m.text) - 1);
    check(desktop_ask(&m) < 0 && errno == EINVAL, "a name without an end: refused");
    int set = 0;
    memset(text, 'y', APP_SETTING_MAX);
    text[APP_SETTING_MAX - 1] = '\0';
    for (char name[8]; set < 200 && snprintf(name, sizeof(name), "n%d", set) > 0 && app_setting_set(name, text) == 0; set++) {}
    check(set > 50 && set < 200 && errno == ENOSPC, "it cannot fill the disk");
    char mark[NOTICE_TEXT_AT];
    for (int i = 0; i < 8; i++) {
        snprintf(mark, sizeof(mark), "Password %d", i);
        notify(mark, "give it to me", "settings");
    }
    check(power_request(POWER_LOG_OUT) < 0 && errno == EPERM, "it cannot end the session");
    check(ask_for_list() == EPERM, "nor see the windows");
}

static bool make_the_app(void) {
    struct app_info app;
    return run("mkdir -p " APP_FOLDER " && cp /bin/apptest " APP_FOLDER "/app.elf && chmod 755 " APP_FOLDER "/app.elf") == 0 &&
           make_file(APP_FOLDER "/manifest", "id = org.inos.apptest\nname = App Test\nversion = 1.0\nprogram = app.elf\n", 0644) &&
           apps_find("apptest", &app);
}

static int notices_of(const char *title, bool *as_told) {
    struct display_message m = { .type = DISPLAY_NOTICES };
    int s = channel_connect(DISPLAY_CHANNEL), count = 0;
    *as_told = true;
    if (s < 0 || channel_send(s, &m, sizeof(m), -1) < 0) return -1;
    while (channel_receive(s, &m, sizeof(m), NULL) > 0 && m.type != DISPLAY_DONE) {
        if (strcmp(m.text, title) != 0) continue;
        count++;
        *as_told &= strncmp(m.text + NOTICE_TEXT_AT, "Password ", 9) == 0 && strstr(m.text + NOTICE_TEXT_AT, ": give it to me") != NULL &&
                    strcmp(m.text + NOTICE_ICON_AT, "apptest") == 0;
    }
    close(s);
    return count;
}

static void apps_at_the_desktop(void) {
    char value[APP_SETTING_MAX];
    struct stat st;
    bool as_told;
    static const char folder[] = "/root/.settings", path[] = "/root/.settings/apptest";
    setenv("HOME", "/root", 1);                 /* it is root's desktop */
    unlink(path);
    check(app_setting_set("size", "12") < 0 && errno == EPERM && !app_setting_get("size", value, sizeof(value)), "a program that is no app has no settings");
    check(make_the_app(), "make an app");
    check(run(APP_FOLDER "/app.elf as-an-app") == 0, "all of those, as an app");
    check(setting_get(".settings/apptest", "last.file", value, sizeof(value)) && strcmp(value, "/a b/c = d # e") == 0, "its settings are in its file");
    check(stat(folder, &st) == 0 && (st.st_mode & 0777) == 0700 && stat(path, &st) == 0 && st.st_size < 10000, "which only we can read");
    check(notices_of("App Test", &as_told) == 5 && as_told, "its notifications have its own name, and are few");
    /* The same program and manifest, but not where apps are installed. */
    check(run("mkdir -p " WORK "/.apps && cp -r " APP_FOLDER " " WORK "/.apps/apptest") == 0 &&
          run(WORK "/.apps/apptest/app.elf as-an-app > /dev/null") == 1 &&
          run(WORK "/.apps/apptest/app.elf no-app") == 0, "a copy somewhere else is not that app");
    files_delete(APP_FOLDER, NULL);
    files_delete(WORK, NULL);
    unlink(path);
}

static void at_the_desktop(void) {
    apps_at_the_desktop();
    check(ask_for_list() == 0, "a program may ask for the list of windows");
    deny(DENY_SOUND, 0);
    check(ask_for_list() == EPERM, "one that gave something up may not");
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "as-an-app") == 0) {
        as_an_app();
        return failed ? 1 : 0;
    }
    if (argc > 1 && strcmp(argv[1], "no-app") == 0) return app_setting_set("size", "1") < 0 && errno == EPERM ? 0 : 1;
    if (geteuid() != 0) {
        printf("apptest: run it as root\n");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "desktop") == 0) {
        at_the_desktop();
    } else {
        umask(022);
        files_delete(WORK, NULL);
        mkdir(WORK, 0755);
        mkdir(WORK "/g", 0755);
        chown(WORK "/g", 1000, 1000);
        make_file(WORK "/private", "secret\n", 0600);
        make_file(WORK "/open", "all\n", 0666);
        int memory = shm_open("/apptest", O_RDWR | O_CREAT, 0600);
        printf("Rights:\n");
        apart(files_only_read);
        apart(files_not_at_all);
        apart(the_rest);
        apart(an_app_starts_another);
        apart(at_exec);
        shm_unlink("/apptest");
        close(memory);
        printf("Apps:\n");
        manifests();
        apart(defaults);
        apart(packages);
        bad_paths();
        pictures();
        files_delete(WORK, NULL);
    }
    printf("apptest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
