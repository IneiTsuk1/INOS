/* admintest: checks statvfs, mount, umount, ping, net_renew and
   net_configure, and who may use them. The self-test runs it as root, with the disk nvme0 and QEMU's
   network. */
#include "libc.h"
#include "sys/statvfs.h"

#define DISK     "nvme0"
#define PLACE    "/mnt/nvme0"
#define ELSEWHERE "/mnt/admintest"
#define GUEST    1000
#define ROUTER   0x0A000202u            /* 10.0.2.2 */
#define ROUNDS   40

static int failed;

static void check(const char *what, bool ok) {
    printf("  %s %s\n", ok ? "ok    " : "FAILED", what);
    failed += !ok;
}

static bool fails(int64_t result, int error) {
    return result == -1 && errno == error;
}

/* Run `test` in a child as guest, or as root without some rights. */
static bool in_child(bool (*test)(void), bool guest, int denied) {
    int status;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (denied) deny(denied, 0);
        if (guest && (setgid(GUEST) < 0 || setuid(GUEST) < 0)) _exit(1);
        _exit(test() ? 0 : 1);
    }
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool may_not_manage(void) {
    struct net_setup setup = { .use_dhcp = 1 };
    return fails(mount("tmpfs", ELSEWHERE, NULL), EPERM) && fails(umount(PLACE), EPERM) && fails(net_renew(), EPERM) &&
           fails(net_configure(&setup), EPERM);
}

static bool may_not_ping(void) {
    return fails(ping(ROUTER, 100, NULL), EPERM);
}

static bool may_ping(void) {
    return ping(ROUTER, 1000, NULL) >= 0;
}

static bool may_ask_how_full(void) {
    struct statvfs st;
    return statvfs("/", &st) == 0 && st.f_blocks > 0;
}

static bool same_after_a_file(const char *path) {
    struct statvfs before, with, after;
    static char data[64 * 1024];
    int fd = statvfs("/fat", &before) == 0 ? open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
    if (fd < 0) return false;
    bool ok = write(fd, data, sizeof(data)) == sizeof(data);
    close(fd);
    ok = ok && statvfs(path, &with) == 0 && unlink(path) == 0 && statvfs("/fat", &after) == 0;
    return ok && (before.f_bfree - with.f_bfree) * before.f_frsize == sizeof(data) && after.f_bfree == before.f_bfree;
}

/* Reading the mount table while it changes: with one lock taken twice, this
   stopped for ever. */
static bool table_while_mounting(void) {
    int status;
    pid_t reader = fork();
    if (reader == 0) {
        char text[2048];
        for (;;) {
            int fd = open("/proc/volumes", O_RDONLY);
            while (fd >= 0 && read(fd, text, sizeof(text)) > 0) { }
            close(fd);
        }
    }
    bool ok = reader > 0;
    for (int i = 0; i < ROUNDS && ok; i++) ok = mount("tmpfs", ELSEWHERE, NULL) == 0 && umount(ELSEWHERE) == 0;
    kill(reader, SIGKILL);
    waitpid(reader, &status, 0);
    return ok;
}

int main(void) {
    struct statvfs st;
    struct stat file;
    uint32_t ttl = 0;

    check("the root disk says how full it is", statvfs("/", &st) == 0 && st.f_blocks * st.f_frsize > (40u << 20) &&
          st.f_bfree > 0 && st.f_bfree < st.f_blocks);
    check("so does /tmp", statvfs("/tmp", &st) == 0 && st.f_blocks * st.f_frsize == 16u << 20);
    check("/proc does not count", statvfs("/proc", &st) == 0 && st.f_blocks == 0);
    check("a path that is not there", fails(statvfs("/nosuch/x", &st), ENOENT));
    check("a bad pointer", fails(statvfs("/", (struct statvfs *)8), EFAULT));
    check("a FAT disk counts what a file takes", same_after_a_file("/fat/ADMIN.TMP"));

    mount(DISK, PLACE, NULL);                   /* unless it is there already */
    int fd = open(PLACE "/hello.txt", O_RDONLY);
    check("a disk with an open file stays", fd >= 0 && fails(umount(PLACE), EBUSY));
    close(fd);
    check("without one it goes", umount(PLACE) == 0 && stat(PLACE "/hello.txt", &file) < 0);
    check("once", fails(umount(PLACE), EINVAL));
    check("it can come back elsewhere", mount(DISK, ELSEWHERE, "ext2") == 0 && stat(ELSEWHERE "/hello.txt", &file) == 0);
    check("but not twice", fails(mount(DISK, PLACE, NULL), EBUSY));
    check("and back where it was", umount(ELSEWHERE) == 0 && mount(DISK, PLACE, NULL) == 0 && stat(PLACE "/hello.txt", &file) == 0);
    check("a disk that is not there", fails(mount("nosuch0", ELSEWHERE, NULL), ENODEV));
    check("a disk with no file system", fails(mount("vda", ELSEWHERE, NULL), EINVAL));
    check("a name that is too long", fails(mount("a-name-that-is-far-too-long", ELSEWHERE, NULL), ENAMETOOLONG));
    check("the root disk stays", fails(umount("/"), EBUSY));
    check("mounting while others read the table", table_while_mounting());

    check("the router answers", ping(ROUTER, 1000, &ttl) >= 0 && ttl > 0);
    check("nobody answers", fails(ping(0x0A0002C8, 200, NULL), ETIMEDOUT));
    check("too long a wait", fails(ping(ROUTER, 1000000, NULL), EINVAL));
    struct net_setup setup = { .address = 0x0A00024D, .netmask = 0xFFFFFF00, .gateway = ROUTER, .dns = 0x0A000203 };
    check("a fixed address", net_configure(&setup) == 0 && ping(ROUTER, 1000, NULL) >= 0);
    setup.netmask = 0xFF00FF00;
    check("a netmask that is none", fails(net_configure(&setup), EINVAL));
    setup.netmask = 0xFFFFFF00;
    setup.gateway = 0x0B000001;
    check("a router on another network", fails(net_configure(&setup), EINVAL));
    check("a new address", net_renew() == 0 && ping(ROUTER, 1000, NULL) >= 0);

    check("guest may not mount, unmount or renew", in_child(may_not_manage, true, 0));
    check("nor may root in an app with fewer rights", in_child(may_not_manage, false, DENY_SOUND));
    check("guest may ping", in_child(may_ping, true, 0));
    check("but not in an app without the network", in_child(may_not_ping, true, DENY_NETWORK));
    check("guest may ask how full a disk is", in_child(may_ask_how_full, true, 0));

    printf(failed ? "admintest: %d FAILED\n" : "admintest: all ok\n", failed);
    return failed ? 1 : 0;
}
