/* cryptdisk: encrypted disks, in the format that Linux uses (LUKS; docs/storage.md).
   Root only.
     cryptdisk open [-r] DISK   ask for its passphrase, and mount what is in it
     cryptdisk close NAME       unmount that, and lock it again
     cryptdisk format [-y] DISK make DISK an encrypted one: what was on it is lost
   -r: nothing on it can be changed. -y: do not ask whether to go on. */
#include "libc.h"
#include "account.h"
#include "hash.h"
#include "luks.h"
#include "mkext.h"
#include "storage.h"
#include "sys/random.h"

#define PASSPHRASE_MOST 512
#define VOLUMES 32

static struct volume volumes[VOLUMES];
static int volume_count;                /* what find found there */

static int usage(void) {
    fprintf(stderr, "Usage: cryptdisk open [-r] DISK | close NAME | format [-y] DISK\n");
    return 2;
}

static int fail(const char *disk, const char *why) {
    fprintf(stderr, "cryptdisk: %s: %s\n", disk, why);
    return 1;
}

static const char *words(int error) {
    return error == ENODEV ? "there is no such disk" :
           error == EBUSY ? "it is in use: unmount it first" :
           error == EROFS ? "it can only be read" :
           error == ENOSPC ? "too many are open" :
           error == EPERM ? "only root can do this" : strerror(error);
}

/* Read a passphrase: with a question, if there is somebody to read that. */
static bool ask(const char *question, char *out) {
    return account_read_line(isatty(0) ? question : NULL, out, PASSPHRASE_MOST, true) == 0;
}

static const struct volume *find(const char *name) {
    volume_count = volumes_list(volumes, VOLUMES);
    for (int i = 0; i < volume_count; i++) if (strcmp(volumes[i].name, name) == 0) return &volumes[i];
    return NULL;
}

static int trouble;                     /* why the disk could not be read or written */

static bool transfer(void *context, bool write, uint64_t sector, uint32_t count, void *buffer) {
    ssize_t n = write ? disk_write(context, sector, count, buffer) : disk_read(context, sector, count, buffer);
    if (n < 0) trouble = errno;
    return n == (ssize_t)count;
}

static bool write_open(void *context, uint64_t sector, uint32_t count, const void *data) {
    return disk_write(context, sector, count, data) == (ssize_t)count;
}

/* The disk of that name; false if there is none or it is in use, and it has said so:
   before anybody types a passphrase in vain. */
static bool find_disk(const char *name, struct luks_disk *disk) {
    static uint8_t sector[512];
    if (disk_read(name, 0, 1, sector) < 0) {
        fail(name, words(errno));
        return false;
    }
    const struct volume *v = find(name);
    if (v == NULL) {
        fail(name, words(ENODEV));
        return false;
    }
    if (volume_in_use(volumes, volume_count, name)) {
        fail(name, words(EBUSY));
        return false;
    }
    *disk = (struct luks_disk){ .context = (void *)v->name, .sectors = (uint64_t)v->kb * 2, .transfer = transfer };
    return true;
}

/* Give the kernel the key. Its name for the open disk goes into `name`. 0 or errno. */
static int unlock(const char *disk, struct luks_opened *key, bool read_only, char name[16]) {
    struct disk_crypt r = { .size = sizeof(r), .action = DISK_CRYPT_OPEN, .start = key->start, .sectors = key->sectors,
                            .first = key->first, .sector_size = key->sector_size, .key_bytes = (uint32_t)key->key_bytes,
                            .flags = read_only ? DISK_CRYPT_READ_ONLY : 0 };
    snprintf(r.disk, sizeof(r.disk), "%s", disk);
    memcpy(r.key, key->key, sizeof(r.key));
    int error = disk_crypt(&r) < 0 ? errno : 0;
    snprintf(name, 16, "%s", r.name);
    wipe(&r, sizeof(r));
    wipe(key, sizeof(*key));
    return error;
}

/* Say where it is now. */
static void say_open(const char *disk, const char *name) {
    int count = volumes_list(volumes, VOLUMES);
    bool mounted = false;
    for (int i = 0; i < count; i++) {
        const struct volume *v = &volumes[i];
        if (!v->mounted || (strcmp(v->name, name) != 0 && strcmp(v->whole, name) != 0)) continue;
        printf("%s is open as %s, mounted at %s%s\n", disk, v->name, v->path, v->read_only ? ", to be read" : "");
        mounted = true;
    }
    if (!mounted) printf("%s is open as %s. It holds no file system that INOS knows\n", disk, name);
}

static int open_disk(const char *name, bool read_only) {
    static char passphrase[PASSPHRASE_MOST];
    struct luks_disk disk;
    struct luks_opened key;
    char opened[16];
    if (!find_disk(name, &disk)) return 1;
    if (!ask("Passphrase: ", passphrase)) return fail(name, "no passphrase");
    trouble = 0;
    const char *wrong = luks_open(&disk, passphrase, &key);
    wipe(passphrase, sizeof(passphrase));
    if (wrong) return fail(name, trouble ? words(trouble) : wrong);
    int error = unlock(name, &key, read_only, opened);
    if (error) return fail(name, words(error));
    say_open(name, opened);
    return 0;
}

static int close_disk(const char *name) {
    int count = volumes_list(volumes, VOLUMES);
    struct disk_crypt r = { .size = sizeof(r), .action = DISK_CRYPT_CLOSE };
    for (int i = 0; i < count; i++) {                   /* the encrypted disk's own name will do too */
        if (volumes[i].under[0] && strcmp(volumes[i].under, name) == 0) name = volumes[i].name;
    }
    for (int i = 0; i < count; i++) {
        const struct volume *v = &volumes[i];
        if (!v->mounted || (strcmp(v->name, name) != 0 && strcmp(v->whole, name) != 0)) continue;
        if (umount(v->path) < 0) return fail(v->path, errno == EBUSY ? "files on it are in use" : words(errno));
    }
    snprintf(r.name, sizeof(r.name), "%s", name);
    if (disk_crypt(&r) == 0) return 0;
    return fail(name, errno == EINVAL ? "it is no open encrypted disk" : words(errno));
}

/* How much memory finding the key takes: much, so that guessing is slow, but not more
   than a computer with less memory than this one has. */
static uint32_t memory_to_use(void) {
    struct sysinfo s;
    uint64_t kib = sysinfo(&s) == 0 ? s.totalram * s.mem_unit / 1024 / 8 : 0;
    return kib < 32768 ? 32768 : kib > 262144 ? 262144 : (uint32_t)kib;
}

static int format_disk(const char *name, bool sure) {
    static char passphrase[PASSPHRASE_MOST], again[PASSPHRASE_MOST];
    struct luks_disk disk;
    struct luks_opened key;
    char opened[16], answer[32];
    uint8_t random[32];
    if (!find_disk(name, &disk)) return 1;
    if (!sure) {
        printf("Everything on %s (%lu MiB) will be lost. Type its name to go on: ", name, (unsigned long)(disk.sectors / 2048));
        fflush(stdout);
        if (account_read_line(NULL, answer, sizeof(answer), false) != 0 || strcmp(answer, name) != 0) return fail(name, "nothing was changed");
    }
    if (!ask("New passphrase: ", passphrase) || !ask("Again: ", again)) return fail(name, "no passphrase");
    bool same = strcmp(passphrase, again) == 0, empty = passphrase[0] == '\0';
    wipe(again, sizeof(again));
    if (!same || empty) {
        wipe(passphrase, sizeof(passphrase));
        return fail(name, empty ? "it needs a passphrase" : "the two are not the same");
    }
    trouble = 0;
    const char *wrong = luks_format(&disk, passphrase, memory_to_use(), &key);
    wipe(passphrase, sizeof(passphrase));
    if (wrong) return fail(name, trouble ? words(trouble) : wrong);
    /* Nothing is mounted from it yet: what is in it is no file system. */
    uint64_t sectors = key.sectors;
    int error = unlock(name, &key, false, opened);
    if (error) return fail(name, words(error));
    if (getrandom(random, sizeof(random), 0) != (ssize_t)sizeof(random)) wrong = "there are no random numbers";
    if (!wrong) wrong = mkext(sectors, write_open, opened, "inos-data", (uint32_t)time(NULL), random);
    char place[32];
    snprintf(place, sizeof(place), "/mnt/%s", opened);
    if (!wrong && mount(opened, place, NULL) < 0) wrong = strerror(errno);
    if (wrong) return fail(name, wrong);
    say_open(name, opened);
    return 0;
}

int main(int argc, char **argv) {
    bool read_only = false, sure = false;
    if (argc < 3) return usage();
    const char *what = argv[1];
    int option;
    while ((option = getopt(argc - 1, argv + 1, "ry")) != -1) {
        if (option == 'r' && strcmp(what, "open") == 0) read_only = true;
        else if (option == 'y' && strcmp(what, "format") == 0) sure = true;
        else return usage();
    }
    if (argc - 1 - optind != 1) return usage();
    const char *disk = argv[1 + optind];
    if (strcmp(what, "open") == 0) return open_disk(disk, read_only);
    if (strcmp(what, "close") == 0) return close_disk(disk);
    if (strcmp(what, "format") == 0) return format_disk(disk, sure);
    return usage();
}
