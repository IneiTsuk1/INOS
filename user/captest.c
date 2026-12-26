/* captest: capabilities (docs/security.md): each part of root's power by
   itself, giving it up and keeping it, and the limits of an app that
   is not started with `app run`. Run as root; the self-test does. */
#include "libc.h"
#include "caps.h"
#include "files.h"
#include "service.h"

#define WORK   "/tmp/captest"
#define GUEST  1000
#define OWN    "/home/guest/.apps"

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

static bool failed_with(int64_t result, int e) {
    return result < 0 && errno == e;
}

/* In a child of its own: what that gives up is gone for good. */
static bool apart(bool (*test)(int), int value) {
    int status;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) _exit(test(value) ? 0 : 1);
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool become(uid_t uid) {
    return setgid(uid) == 0 && setuid(uid) == 0;
}

/* Run a program and read what it says. By fork and execve, or by spawn. */
static bool says(char *const argv[], bool spawned, const char *want) {
    char out[512];
    int ends[2], status;
    size_t used = 0;
    if (pipe2(ends, O_CLOEXEC) < 0) return false;
    pid_t pid;
    if (spawned) {
        struct spawn_request r = { argv[0], argv[1] ? argv[1] : "", { -1, ends[1], ends[1] }, 0 };
        pid = spawn(&r);
    } else if ((pid = fork()) == 0) {
        dup2(ends[1], 1);
        dup2(ends[1], 2);
        execv(argv[0], argv);
        _exit(127);
    }
    close(ends[1]);
    for (ssize_t n; used + 1 < sizeof(out) && (n = read(ends[0], out + used, sizeof(out) - 1 - used)) > 0; ) used += (size_t)n;
    out[used] = '\0';
    close(ends[0]);
    return pid > 0 && waitpid(pid, &status, 0) == pid && strstr(out, want) != NULL;
}

/* ---- Each by itself ---------------------------------------------------------------- */

/* Is a file opened? */
static bool opens(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd >= 0) close(fd);
    return fd >= 0;
}

/* Everything that the calling program may do, found out by trying. None of
   it changes anything: where the kernel lets us, the rest of the call is wrong. */
static int may(void) {
    int caps = 0;
    struct display_info info;
    if (opens("/etc/shadow", O_RDWR)) caps |= CAP_FILES;
    if (opens("/etc/shadow", O_RDONLY)) caps |= CAP_READ_FILES;
    if (kill(getppid(), 0) == 0) caps |= CAP_PROCESSES;
    if (setpriority(PRIO_PROCESS, 0, -1) == 0) caps |= CAP_RESOURCES;
    if (!failed_with(umount("/nosuch"), EPERM)) caps |= CAP_MOUNT;
    if (!failed_with(net_configure(NULL), EPERM)) caps |= CAP_NETWORK;
    if (!failed_with(reboot(12345), EPERM)) caps |= CAP_POWER;
    int display = display_open(&info);
    if (!failed_with(display, EPERM)) caps |= CAP_DISPLAY;
    if (display >= 0) close(display);
    if (!failed_with(init_request(INIT_START_SERVICE, "nosuch", "", NULL), EPERM)) caps |= CAP_SERVICES;
    if (!failed_with(module_unload("nosuch"), EPERM)) caps |= CAP_MODULES;
    if (seteuid(4242) == 0) caps |= CAP_USERS;  /* last: there may be no way back */
    return caps;
}

/* CAP_FILES can also read. */
static int with_reading(int caps) {
    return caps & CAP_FILES ? caps | CAP_READ_FILES : caps;
}

static bool only_this(int caps) {
    return caps_limit(caps) == caps && caps_now() == caps && may() == with_reading(caps);
}

/* The same without being root. */
static bool only_this_kept(int caps) {
    return caps_keep(caps) == caps && become(65534) && caps_now() == caps && may() == with_reading(caps);
}

static void one_by_one(void) {
    char name[128], what[160];
    check(caps_now() == CAP_ALL && caps_limit(CAP_ALL) == CAP_ALL, "root has every capability");
    check(apart(only_this, CAP_ALL), "and may do all that they are for");
    for (int cap = 1; cap < CAP_ALL; cap <<= 1) {
        caps_text(cap, name, sizeof(name));
        snprintf(what, sizeof(what), "root with only \"%s\": that, and nothing else", name);
        check(apart(only_this, cap), what);
        snprintf(what, sizeof(what), "nobody with \"%s\": the same", name);
        check(apart(only_this_kept, cap), what);
    }
}

/* ---- Root with none ------------------------------------------------------------------- */

static bool no_files(int value) {
    (void)value;
    struct stat st;
    return caps_limit(0) == 0 && getuid() == 0 && opens("/etc/passwd", O_RDONLY) &&
           failed_with(open("/etc/passwd", O_WRONLY), EACCES) && failed_with(open("/etc/new", O_WRONLY | O_CREAT, 0644), EACCES) &&
           failed_with(chmod("/etc/shadow", 0666), EPERM) && failed_with(chown("/etc/shadow", GUEST, GUEST), EPERM) &&
           failed_with(unlink("/bin/sh"), EACCES) && failed_with(rename("/etc/passwd", "/tmp/p"), EACCES) &&
           failed_with(stat("/root/x", &st), EACCES) && failed_with(access("/etc/shadow", R_OK), EACCES) &&
           failed_with(shm_open("/captest", O_RDWR, 0), EACCES) && failed_with(shm_unlink("/captest"), EACCES);
}

static bool no_users(int value) {
    (void)value;
    return caps_limit(0) == 0 && failed_with(setuid(GUEST), EPERM) && failed_with(seteuid(GUEST), EPERM) &&
           failed_with(setgid(GUEST), EPERM) && failed_with(setegid(GUEST), EPERM) && setuid(0) == 0 && geteuid() == 0;
}

static bool only_own_children(int value) {
    (void)value;
    int status, parent = getppid();
    if (caps_limit(CAP_USERS) != CAP_USERS) return false;
    pid_t child = fork();
    if (child == 0) for (;;) pause();
    bool ok = failed_with(kill(parent, 0), EPERM) && failed_with(setpriority(PRIO_PROCESS, parent, 5), EPERM);
    ok = ok && kill(child, SIGKILL) == 0 && waitpid(child, &status, 0) == child;
    return ok && seteuid(GUEST) == 0 && failed_with(kill(parent, 0), EPERM);   /* its real user is still root */
}

static bool no_way_back(int value) {
    (void)value;
    char *const caps[] = { "/bin/caps", NULL };
    return caps_limit(CAP_MOUNT | CAP_USERS) == (CAP_MOUNT | CAP_USERS) && caps_limit(CAP_ALL) == (CAP_MOUNT | CAP_USERS) &&
           failed_with(caps_keep(CAP_POWER), EPERM) && says(caps, false, "now: users,mount\nat most: users,mount\n") &&
           says(caps, true, "now: users,mount\nat most: users,mount\n");
}

static bool for_a_moment(int value) {
    (void)value;
    return seteuid(GUEST) == 0 && caps_now() == 0 && !opens("/etc/shadow", O_RDONLY) && seteuid(0) == 0 && caps_now() == CAP_ALL;
}

static bool gone_with_root(int value) {
    (void)value;
    return become(GUEST) && caps_now() == 0 && may() == 0 && failed_with(caps_keep(CAP_FILES), EPERM);
}

static bool kept_through_execve(int value) {
    (void)value;
    char *const caps[] = { "/bin/caps", NULL };
    return caps_keep(CAP_NETWORK) == CAP_NETWORK && become(GUEST) && says(caps, false, "now: network\nat most: all\n");
}

static bool fewer_after_deny(int value) {
    (void)value;
    return deny(DENY_SOUND, 0) == DENY_SOUND && caps_now() == (CAP_ALL & ~CAP_MANAGE);
}

static bool no_such(int value) {
    (void)value;
    return failed_with(caps_limit(CAP_ALL + 1), EINVAL) && failed_with(caps_limit(-1), EINVAL) &&
           failed_with(caps_keep(CAP_ALL + 1), EINVAL) && caps_now() == CAP_ALL;
}

static bool peers_know(int value) {
    (void)value;
    int ends[2];
    struct unix_peer peer;
    return caps_limit(CAP_POWER) == CAP_POWER && socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0 &&
           unix_peer(ends[0], &peer) == 0 && peer.caps == CAP_POWER;
}

/* ---- Starting programs ------------------------------------------------------------------ */

static bool set_user_id(int limit) {
    char *const id[] = { WORK "/id", NULL };
    const char *want = limit == CAP_ALL ? "euid=0(root)" : "uid=1000(guest) gid=1000(guest)\n";
    return become(GUEST) && caps_limit(limit) == limit && says(id, false, want) && says(id, true, want);
}

static bool spawn_priority(int value) {
    (void)value;
    struct spawn_request r = { "/bin/true", "", { -1, -1, -1 }, -5 };
    int status;
    if (setpriority(PRIO_PROCESS, 0, -3) < 0 || !become(GUEST) || !failed_with(spawn(&r), EPERM)) return false;
    r.nice = -3;                                /* our own */
    pid_t pid = spawn(&r);
    return pid > 0 && waitpid(pid, &status, 0) == pid;
}

static bool make_app(const char *dir, const char *permissions) {
    char path[96], text[160];
    struct stat st;
    snprintf(path, sizeof(path), "%s/app.elf", dir);
    if (mkdir(dir, 0755) < 0 && stat(dir, &st) < 0) return false;
    if (files_copy("/bin/caps", path, NULL) != 0 && access(path, X_OK) < 0) return false;
    if (chmod(path, 0755) < 0 || permissions == NULL) return permissions == NULL;
    snprintf(path, sizeof(path), "%s/manifest", dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    snprintf(text, sizeof(text), "id = org.inos.captest\nname = Test\nversion = 1\nprogram = app.elf\npermissions = %s\n", permissions);
    bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    if (fd >= 0) close(fd);
    return ok;
}

static bool app_says(const char *path, int denied) {
    char want[32];
    snprintf(want, sizeof(want), "given up: %d\n", denied);
    return says((char *const[]){ (char *)path, NULL }, false, want) && says((char *const[]){ (char *)path, NULL }, true, want);
}

static bool apps_by_path(int value) {
    (void)value;
    umask(022);
    mkdir(OWN, 0755);
    bool ok = make_app(OWN "/captest", "network") && app_says(OWN "/captest/app.elf", DENY_ALL & ~DENY_NETWORK);
    ok = ok && symlink(OWN "/captest/app.elf", "/home/guest/link") == 0 && app_says("/home/guest/link", DENY_ALL & ~DENY_NETWORK);
    unlink("/home/guest/link");
    ok = ok && app_says("/home/guest/../guest//.apps/./captest/app.elf", DENY_ALL & ~DENY_NETWORK);
    ok = ok && chmod(OWN "/captest/manifest", 0) == 0 && app_says(OWN "/captest/app.elf", DENY_ALL & ~DENY_NETWORK);
    ok = ok && unlink(OWN "/captest/manifest") == 0 && app_says(OWN "/captest/app.elf", DENY_ALL);
    return ok && app_says("/bin/caps", 0);
}

static void starting(void) {
    files_delete(WORK, NULL);
    mkdir(WORK, 0755);
    check(files_copy("/bin/id", WORK "/id", NULL) == 0 && chmod(WORK "/id", 04755) == 0, "make a set-user-id program");
    check(apart(set_user_id, CAP_ALL), "it runs as root, with execve and with spawn");
    check(apart(set_user_id, CAP_ALL & ~CAP_POWER), "but not for a program that can never have all of root");
    check(apart(spawn_priority, 0), "spawn gives no priority that we may not take");
    files_delete(OWN "/captest", NULL);
    check(make_app("/apps/captest", "files-read sound") &&
          app_says("/apps/captest/app.elf", DENY_ALL & ~(DENY_READ | DENY_SOUND)), "an app has its limits when its program is started by path");
    files_delete("/apps/captest", NULL);
    check(chown("/home/guest", GUEST, GUEST) == 0, "guest has a home");
    int status;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) _exit(become(GUEST) && apps_by_path(0) ? 0 : 1);
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "a user's own app too, also through a link; and without a manifest it may do nothing");
    files_delete(OWN, NULL);
    files_delete(WORK, NULL);
}

int main(void) {
    printf("Capabilities:\n");
    if (geteuid() != 0 || caps_now() != CAP_ALL) {
        printf("captest: run it as root, with every capability\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    one_by_one();
    int memory = shm_open("/captest", O_RDWR | O_CREAT, 0600);
    printf("Root with less:\n");
    check(apart(no_files, 0), "without \"files\" even root's own are closed");
    check(apart(no_users, 0), "without \"users\" it stays who it is");
    check(apart(only_own_children, 0), "without \"processes\" it signals only its children");
    check(apart(no_way_back, 0), "what is given up never comes back, and children have no more");
    check(apart(for_a_moment, 0), "another effective user has none; back as root, all");
    check(apart(gone_with_root, 0), "who leaves root leaves them behind");
    check(apart(kept_through_execve, 0), "except those it keeps, also in the next program");
    check(apart(fewer_after_deny, 0), "after deny: none that manage the machine");
    check(apart(peers_know, 0), "the other end of a socket can ask the kernel");
    check(apart(no_such, 0), "bits that do not exist: EINVAL");
    close(memory);
    shm_unlink("/captest");
    printf("Starting programs:\n");
    starting();
    printf("captest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
