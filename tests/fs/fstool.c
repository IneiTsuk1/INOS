/* The kernel's own file system drivers, run on a disk image on this computer: for
   tests/fstest.py, which compares what they say with what other systems say
   (docs/testing.md). Built with sanitizers, so that a damaged disk that makes a
   driver leave its memory is caught. */
#include "blockdev.h"
#include "bcache.h"
#include "exfat.h"
#include "ext4.h"
#include "fsprobe.h"
#include "heap.h"
#include "ntfs.h"
#include "string.h"
#include "thread.h"
#include "fstool.h"
/* The dates are the kernel's; the clock is this computer's. */
#define rtc_read read_the_chip
#include "../../kernel/arch/x86_64/platform/rtc.c"
#undef rtc_read

/* ---- What the drivers call ---------------------------------------------------- */

static uint8_t *image;
static struct blockdev disk = { .name = "disk" };
static bool quiet;
static uint64_t sectors_read, read_limit;       /* 0: none */
static struct thread me;
uint64_t tsc_per_ms = 1000000;

struct thread *thread_current(void) { return &me; }
struct thread *process_current(void) { return &me; }
void mutex_lock(struct mutex *m) {
    if (m->held) host_die("a lock is taken twice");
    m->held = true;
}
void mutex_unlock(struct mutex *m) { m->held = false; }
void *kmalloc(size_t size) {
    if (size > 64 << 20) return NULL;           /* what a damaged disk may ask for */
    uint8_t *p = host_malloc(size);
    memset(p, 0xA5, size);
    return p;
}
void kfree(void *p) { host_free(p); }
void rtc_read(struct date_time *out);
void rtc_read(struct date_time *out) { unix_to_date(host_now(), out); }

void kprintf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    if (!quiet) host_vprint(format, args);
    va_end(args);
}
#define print kprintf

static bool in_range(uint64_t lba, uint32_t count) { return lba <= disk.sectors && count <= disk.sectors - lba; }

bool blockdev_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    if (d != &disk) host_die("a read from another disk");
    sectors_read += count;
    if (read_limit && sectors_read > read_limit) return false;
    if (!in_range(lba, count)) return false;
    memcpy(buffer, image + lba * SECTOR_SIZE, (size_t)count * SECTOR_SIZE);
    return true;
}
bool blockdev_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    if (d != &disk) host_die("a write to another disk");
    if (!d->may_write) host_die("a write to a disk that is only for reading");
    if (!in_range(lba, count)) return false;
    memcpy(image + lba * SECTOR_SIZE, buffer, (size_t)count * SECTOR_SIZE);
    return true;
}
bool blockdev_flush(struct blockdev *d) { return d == &disk; }
struct blockdev *blockdev_disk(struct blockdev *d, uint64_t *offset) {
    *offset = 0;
    return d;
}
uint64_t bcache_map(struct blockdev *d, uint64_t lba, bool shared, uint32_t valid_bytes) {
    (void)d; (void)lba; (void)shared; (void)valid_bytes;
    return 0;
}

/* ---- Opening ---------------------------------------------------------------------- */

static struct { const struct vfs_ops *ops; void *fs; } at;

static bool open_disk(bool writable) {
    struct fs_identity id;
    if (!fs_identify(&disk, &id)) return false;
    if (strcmp(id.type, "exfat") == 0) {
        at.fs = exfat_open(&disk, writable);
        at.ops = &exfat_ops;
    } else if (strcmp(id.type, "ntfs") == 0) {
        at.fs = ntfs_open(&disk);
        at.ops = &ntfs_ops;
    } else if (memcmp(id.type, "ext", 3) == 0) {
        at.fs = ext4_open(&disk);
        at.ops = at.fs ? ext4_ops_of(at.fs) : NULL;
    } else {
        return false;
    }
    return at.fs != NULL;
}

/* ---- Showing all of it ------------------------------------------------------------ */

static uint32_t crc_table[256];

static uint32_t crc32(uint32_t crc, const uint8_t *data, uint64_t length) {
    if (crc_table[1] == 0) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1;
            crc_table[i] = c;
        }
    }
    crc = ~crc;
    for (uint64_t i = 0; i < length; i++) crc = crc_table[(crc ^ data[i]) & 0xFF] ^ crc >> 8;
    return ~crc;
}

struct entries { struct vfs_node *node; int count, room, most; };

static bool collect(const struct vfs_node *entry, void *context) {
    struct entries *e = context;
    if (e->count == e->most) return false;
    if (e->count == e->room) {
        struct vfs_node *more = host_malloc((size_t)(e->room * 2 + 16) * sizeof(*more));
        if (e->count) memcpy(more, e->node, (size_t)e->count * sizeof(*more));
        host_free(e->node);
        e->node = more;
        e->room = e->room * 2 + 16;
    }
    e->node[e->count++] = *entry;
    return true;
}

static uint8_t piece[1 << 20];
static int shown, show_most;
static uint64_t read_most;                      /* bytes of each file */

/* Read all of a file, in pieces of odd sizes. False on an error. */
static bool checksum(const struct vfs_node *node, uint32_t *crc) {
    uint64_t done = 0, n = 777;
    *crc = 0;
    while (done < node->size && done < read_most) {
        int64_t got = at.ops->read(node, done, piece, n);
        if (got < 0) return false;
        if (got == 0 || (uint64_t)got > n) host_die("a file ended early, or a read gave too much");
        *crc = crc32(*crc, piece, (uint64_t)got);
        done += (uint64_t)got;
        n = n * 3 % sizeof(piece) + 1;
    }
    return true;
}

static void dump(const struct vfs_node *dir, const char *path, int depth) {
    struct entries e = { .most = 100000 };
    at.ops->list(dir, collect, &e);
    for (int i = 0; i < e.count && shown < show_most; i++) {
        struct vfs_node *n = &e.node[i], found;
        char *full = host_malloc(strlen(path) + 80);
        size_t length = strlen(path);
        memcpy(full, path, length);
        full[length] = '/';
        memcpy(full + length + 1, n->name, strlen(n->name) + 1);
        shown++;
        /* What is listed can be found by the name it is listed with. */
        if (!quiet && (!at.ops->lookup(dir, n->name, strlen(n->name), &found) || found.id != n->id ||
                       found.size != n->size || found.mode != n->mode)) {
            print("%s\tNOT FOUND BY ITS NAME\n", full);
        }
        char kind = n->is_directory ? 'd' : vfs_is_link(n) ? 'l' : (n->mode & VFS_MODE_TYPE) == VFS_MODE_FILE ? 'f' : 'o';
        print("%s\t%c\t%lo\t%u\t%u\t%u\t%u\t", full, kind, (unsigned long)(n->mode & 07777), n->uid, n->gid, n->links, n->mtime);
        if (kind == 'l') {
            int64_t got = at.ops->read(n, 0, piece, sizeof(piece) - 1);
            piece[got < 0 ? 0 : got] = '\0';
            print("%s\n", got < 0 ? "ERROR" : (char *)piece);
        } else if (kind == 'f') {
            uint32_t crc;
            if (checksum(n, &crc)) print("%lu %08x\n", (unsigned long)n->size, crc);
            else print("%lu ERROR\n", (unsigned long)n->size);
        } else {
            print("\n");
        }
        if (n->is_directory && depth < 12) dump(n, full, depth + 1);
        host_free(full);
    }
    host_free(e.node);
}

/* ---- Reading here and there ------------------------------------------------------------- */

static uint64_t random_state;
static uint64_t random_number(void) {           /* xorshift64* */
    random_state ^= random_state >> 12;
    random_state ^= random_state << 25;
    random_state ^= random_state >> 27;
    return random_state * 0x2545F4914F6CDD1Dull;
}

/* Every file: many reads at any place must give what one read of all of it gave. */
static int read_here_and_there(const struct vfs_node *dir, int depth) {
    struct entries e = { .most = 100000 };
    int wrong = 0;
    at.ops->list(dir, collect, &e);
    for (int i = 0; i < e.count; i++) {
        struct vfs_node *n = &e.node[i];
        if (n->is_directory) {
            if (depth < 12) wrong += read_here_and_there(n, depth + 1);
            continue;
        }
        if (n->size == 0 || n->size > 64 << 20 || vfs_is_link(n)) continue;
        uint8_t *all = host_malloc(n->size), *some = host_malloc(1 << 17);
        if (at.ops->read(n, 0, all, n->size) == (int64_t)n->size) {
            for (int k = 0; k < 60; k++) {
                uint64_t from = random_number() % (n->size + 10), length = random_number() % (k % 3 ? 5000 : 1 << 17);
                uint64_t want = from >= n->size ? 0 : length < n->size - from ? length : n->size - from;
                int64_t got = at.ops->read(n, from, some, length);
                if (got == (int64_t)want && memcmp(some, all + from, want) == 0) continue;
                print("%s: a read of %lu bytes at %lu is wrong\n", n->name, (unsigned long)length, (unsigned long)from);
                wrong++;
                break;
            }
        }
        host_free(all);
        host_free(some);
    }
    host_free(e.node);
    return wrong;
}

/* ---- Changing ------------------------------------------------------------------------------- */

/* The directory that `path` is in, and its last name. */
static bool find_parent(const char *path, struct vfs_node *dir, const char **name) {
    at.ops->root(at.fs, dir);
    for (;;) {
        while (*path == '/') path++;
        size_t n = 0;
        while (path[n] && path[n] != '/') n++;
        *name = path;
        if (path[n] == '\0') return true;
        struct vfs_node next;
        if (!at.ops->lookup(dir, path, n, &next) || !next.is_directory) return false;
        *dir = next;
        path += n;
    }
}

static uint64_t number(const char *text) {
    uint64_t n = 0;
    while (*text >= '0' && *text <= '9') n = n * 10 + (uint64_t)(*text++ - '0');
    return n;
}

/* Lines of words with tabs between them. What is not "ok" is said, and goes on. */
static void change(const uint8_t *blob, size_t blob_size) {
    char *line;
    for (int count = 1; (line = host_line()) != NULL; count++) {
        char *word[5] = { line, "", "", "", "" };
        int words = 1;
        for (char *p = line; *p; p++) {
            if (*p != '\t' || words == 5) continue;
            *p = '\0';
            word[words++] = p + 1;
        }
        struct vfs_node dir, to, node;
        const char *name, *new_name;
        bool ok = false;
        const char *what = word[0];
        if (strcmp(what, "sync") == 0) ok = at.ops->sync(at.fs);
        else if (!find_parent(word[1], &dir, &name)) ok = false;
        else if (strcmp(what, "mkdir") == 0 || strcmp(what, "create") == 0) {
            ok = !at.ops->lookup(&dir, name, strlen(name), &node) &&
                 at.ops->create(&dir, name, strlen(name), what[0] == 'm', &node);
        } else if (strcmp(what, "rm") == 0) ok = at.ops->remove(&dir, name, strlen(name));
        else if (strcmp(what, "mv") == 0) {
            ok = find_parent(word[2], &to, &new_name) &&
                 at.ops->rename(&dir, name, strlen(name), &to, new_name, strlen(new_name));
        } else if (at.ops->lookup(&dir, name, strlen(name), &node)) {
            if (strcmp(what, "truncate") == 0) ok = at.ops->truncate(&node);
            else if (strcmp(what, "write") == 0) {
                uint64_t offset = strcmp(word[2], "end") == 0 ? VFS_APPEND : number(word[2]);
                uint64_t length = number(word[3]), from = number(word[4]);
                if (from > blob_size || length > blob_size - from) host_die("a write from past the end of the blob");
                int64_t done = at.ops->write(&node, offset, blob + from, length);
                ok = done == (int64_t)length;
                if (!ok) print("%d: wrote %ld of %lu\n", count, (long)done, (unsigned long)length);
            }
        }
        print("%d: %s\n", count, ok ? "ok" : "no");
    }
}

/* ---- Damage ------------------------------------------------------------------------------------ */

#define DAMAGE_MOST 64

/* Change some bytes, where the disk is not empty, and go through all of it: no
   crash, no loop, nothing read out of bounds. What it says does not matter. */
static void damage(uint64_t seed, int rounds, int first) {
    static struct { uint64_t at; uint8_t was; } undo[DAMAGE_MOST];
    uint32_t used = 0, *block = host_malloc((disk.sectors / 8 + 1) * sizeof(*block));
    static const uint8_t none[4096];
    for (uint32_t b = 0; b < disk.sectors / 8; b++) {
        if (memcmp(image + (uint64_t)b * 4096, none, 4096) != 0) block[used++] = b;
    }
    for (int round = first; round < first + rounds; round++) {
        random_state = seed * 1000003 + (uint64_t)round + 1;
        int count = 1 + (int)(random_number() % (round % 4 == 0 ? DAMAGE_MOST : 6));
        /* Most of what matters is near the start of each kind of file system. */
        uint32_t among = round % 2 && used > 64 ? 64 : used;
        for (int i = 0; i < count; i++) {
            uint64_t where = (uint64_t)block[random_number() % among] * 4096 + random_number() % 4096;
            if (round % 8 == 7) where = 1024 * (round & 8 ? 1 : 0) + random_number() % 512;
            undo[i].at = where;
            undo[i].was = image[where];
            uint64_t r = random_number();
            image[where] = r & 1 ? (uint8_t)(r >> 8) : r & 2 ? 0xFF : r & 4 ? 0 : (uint8_t)(image[where] ^ 1 << (r >> 8 & 7));
        }
        sectors_read = 0;
        read_limit = 4000000;
        shown = 0;
        double began = host_seconds();
        if (open_disk(false)) {
            struct vfs_node root;
            struct vfs_usage usage;
            at.ops->root(at.fs, &root);
            dump(&root, "", 0);
            at.ops->usage(at.fs, &usage);
            at.ops->unmount(at.fs);
        }
        if (host_seconds() - began > 20) {
            quiet = false;
            print("round %d took %d seconds\n", round, (int)(host_seconds() - began));
            host_die("a damaged disk keeps it busy");
        }
        for (int i = count - 1; i >= 0; i--) image[undo[i].at] = undo[i].was;
    }
    host_free(block);
}

int fstool_main(int argc, char **argv, uint8_t *bytes, uint64_t size) {
    image = bytes;
    disk.sectors = size / SECTOR_SIZE;
    const char *what = argv[0];
    struct fs_identity id;
    show_most = 1000000;
    read_most = UINT64_MAX;
    if (strcmp(what, "probe") == 0) {
        bool known = fs_identify(&disk, &id);
        print("%s\t%s\t%d\n", known ? id.type : "nothing", known ? id.label : "", known ? (int)id.mark : 0);
        return 0;
    }
    if (strcmp(what, "damage") == 0 && argc >= 3) {
        quiet = true;
        show_most = 3000;
        read_most = 1 << 20;
        damage(number(argv[1]), (int)number(argv[2]), argc > 3 ? (int)number(argv[3]) : 0);
        return 0;
    }
    bool writes = strcmp(what, "change") == 0 && argc == 2;
    disk.may_write = writes;
    if (!open_disk(writes)) host_die("it does not open");
    struct vfs_node root;
    struct vfs_usage usage;
    at.ops->root(at.fs, &root);
    int result = 0;
    if (writes) {
        size_t blob_size;
        uint8_t *blob = host_file(argv[1], &blob_size);
        change(blob, blob_size);
    } else if (strcmp(what, "dump") == 0) {
        at.ops->usage(at.fs, &usage);
        print("usage\t%s\t%u\t%lu\t%lu\n", usage.type, usage.block_size, (unsigned long)usage.blocks, (unsigned long)usage.free);
        dump(&root, "", 0);
    } else if (strcmp(what, "read") == 0 && argc == 2) {
        random_state = number(argv[1]) + 1;
        result = read_here_and_there(&root, 0) ? 1 : 0;
    } else {
        host_die("what?");
    }
    at.ops->unmount(at.fs);
    if (writes) host_save(image);
    return result;
}
