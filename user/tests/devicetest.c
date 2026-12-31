/* devicetest: what the library says about this machine (device.h, storage.h,
   netinfo.h, machine.h), and loading and saving files (files.h). Run as root on the
   self-test's machine. */
#include "libc.h"
#include "device.h"
#include "files.h"
#include "machine.h"
#include "netinfo.h"
#include "power.h"
#include "storage.h"
#include "sys/syscall.h"

#define WORK "/home/devicetest"      /* ext2: /tmp has no links */
#define MOST 64

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

static void devices(void) {
    static struct device all[MOST], disks[MOST];
    static const char *const classes[] = { "display", "speaker", "microphone", "network", "disk", "partition", "keyboard", "mouse" };
    int count = devices_list(NULL, all, MOST);
    bool every = true, once = true, parents = true;
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) every &= devices_list(classes[i], disks, MOST) > 0;
    check(count > 8 && every, "one of each class at least");
    for (int i = 0; i < count; i++) {
        bool found = all[i].parent[0] == '\0';
        for (int j = 0; j < count; j++) {
            once &= i == j || strcmp(all[i].class, all[j].class) != 0 || strcmp(all[i].name, all[j].name) != 0;
            found |= strcmp(all[j].class, "disk") == 0 && strcmp(all[j].name, all[i].parent) == 0;
        }
        parents &= found && (strcmp(all[i].class, "partition") == 0) == (all[i].parent[0] != '\0');
    }
    check(once, "no two of a class have the same name");
    check(parents, "each partition names its disk");
    int found = devices_list("disk", disks, MOST);
    bool stick = false;
    for (int i = 0; i < found; i++) stick |= disks[i].removable && strncmp(disks[i].name, "usb", 3) == 0;
    check(stick && devices_list("disk", disks, 1) == 1 && devices_list("camera", disks, MOST) == 0, "the USB stick can be pulled out");

    int watch = devices_watch();
    struct pollfd p = { .fd = watch, .events = POLLIN };
    check(watch >= 0 && poll(&p, 1, 50) == 0, "nothing changes now");
    fcntl(watch, F_SETFL, O_NONBLOCK);
    check(devices_changed(watch) < 0 && errno == EAGAIN, "so there is nothing to read");
    check(write(watch, "12345678", 8) < 0 && errno == EBADF, "nor to write");
    close(watch);
}

static void disks(void) {
    static struct volume v[MOST];
    int count = volumes_list(v, MOST), root = -1, parts = 0, named = 0;
    char title[64];
    for (int i = 0; i < count; i++) {
        if (v[i].mounted && strcmp(v[i].path, "/") == 0) root = i;
        parts += v[i].parts;
        named += v[i].whole[0] != '\0';
    }
    check(root >= 0 && v[root].counted && v[root].used > 0 && v[root].used < v[root].room && strcmp(v[root].type, "ext2") == 0, "the root disk, and how full it is");
    check(parts > 0 && parts == named, "every disk counts its partitions");
    if (root < 0) return;
    volume_title(&v[root], title, sizeof(title));
    check(strcmp(title, "Hard disk") == 0, "it has a title");
}

static void network(void) {
    struct network_state n;
    network_look(&n);
    check(n.there && n.linked && strcmp(n.address, "10.0.2.15") == 0 && strcmp(n.router, "10.0.2.2") == 0 && strlen(n.mac) == 17 && n.lease > 0 && n.sent > 0,
          "how it is connected");
}

static void machine(void) {
    static struct machine m;
    struct machine_info info;
    machine_describe(&info);
    printf("          %s; %s\n", info.system, info.processor);
    check(strncmp(info.system, "inos ", 5) == 0 && info.processor[0] && info.cpus >= 1 && info.memory > 100u << 20 && info.memory_free < info.memory && info.threads > 3,
          "what it is");
    check(machine_look(&m) && m.cpus == info.cpus && m.busy == 0, "a first look");
    pid_t child = fork();
    if (child == 0) for (;;) {}
    machine_look(&m);                           /* it is not in the first */
    usleep(600000);
    bool found = machine_look(&m), busy = false;
    for (int i = 0; i < m.task_count; i++) busy |= m.tasks[i].id == child && m.tasks[i].busy > 0;
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    check(found && busy && m.busy > 0 && m.busy <= 100, "who is busy since then");
    uint64_t in = 0;
    for (int i = 0; i < m.disk_count; i++) in += m.disks[i].in;
    check(m.disk_count > 0 && in > 1 << 20 && m.has_net && m.net.in > 0 && m.net.out > 0, "what the disks and the network did");
}

static bool has(const char *path, const char *text) {
    size_t length;
    char *all = files_load(path, 1000, &length);
    bool same = all && length == strlen(text) && memcmp(all, text, length + 1) == 0;
    free(all);
    return same;
}

static void files(void) {
    struct stat st;
    files_delete(WORK, NULL);
    mkdir(WORK, 0755);
    check(files_save(WORK "/a", "one\n", 4) == 0 && has(WORK "/a", "one\n"), "save a new file");
    chmod(WORK "/a", 0640);
    chown(WORK "/a", 1000, 1000);
    check(files_save(WORK "/a", "second", 6) == 0 && has(WORK "/a", "second"), "and again");
    check(stat(WORK "/a", &st) == 0 && (st.st_mode & 0777) == 0640 && st.st_uid == 1000 && st.st_gid == 1000, "it keeps its owner and permissions");
    symlink("a", WORK "/link");
    check(files_save(WORK "/link", "3", 1) == 0 && has(WORK "/a", "3") && lstat(WORK "/link", &st) == 0 && S_ISLNK(st.st_mode), "through a link, which stays one");
    link(WORK "/a", WORK "/b");
    check(files_save(WORK "/a", "both", 4) == 0 && has(WORK "/b", "both"), "a file with two names stays one file");
    check(files_save(WORK "/empty", "", 0) == 0 && has(WORK "/empty", ""), "an empty one");
    check(files_load(WORK "/b", 3, NULL) == NULL && errno == EFBIG, "too big to load");
    check(files_load(WORK, 1000, NULL) == NULL && errno == EINVAL && files_load(WORK "/none", 9, NULL) == NULL && errno == ENOENT, "a folder, and none");
    char *text = files_load("/proc/uptime", 100, NULL);
    check(text && strchr(text, '.'), "a file in /proc, which has no size");
    free(text);
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        if (setgid(1000) < 0 || setuid(1000) < 0) _exit(99);
        umask(022);
        bool shared = files_save(WORK "/b", "guest's", 7) == 0 && has(WORK "/b", "guest's");      /* its own, in root's folder */
        bool refused = files_save(WORK "/new", "x", 1) < 0 && errno == EACCES;
        bool kept = files_save(WORK "/empty", "x", 1) < 0 && errno == EACCES;
        bool power = power_request(POWER_OFF) < 0 && errno == EPERM;
        _exit(!shared | !refused << 1 | !kept << 2 | !power << 3);
    }
    int status = -1;
    waitpid(child, &status, 0);
    if (status) printf("          status %x\n", (unsigned)status);
    check(status == 0, "another user: only what is theirs, and not the power button");
    char *names = NULL;
    size_t room = 0;
    FILE *f = popen("ls -a " WORK, "r");
    int count = 0;
    while (f && getline(&names, &room, f) > 0) count++;
    if (f) pclose(f);
    free(names);
    check(count == 4, "nothing else is left there");
    files_delete(WORK, NULL);
}

int main(void) {
    printf("Devices:\n");
    devices();
    disks();
    network();
    machine();
    printf("Files:\n");
    files();
    printf("devicetest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
