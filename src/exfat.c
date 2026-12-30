#include "exfat.h"
#include "blockdev.h"
#include "heap.h"
#include "mutex.h"
#include "path.h"
#include "print.h"
#include "rtc.h"
#include "string.h"

/* ---- What is on the disk -------------------------------------------------------
   Clusters, as on FAT32, but which are free is in a bitmap. A file whose clusters
   follow each other says so ("contiguous"), and then the FAT is not used for it.
   A file is a set of 32-byte entries in its directory: one with times and
   attributes, one with sizes and the first cluster, and its name in UTF-16, 15
   characters in each. Little-endian. */

#define BOOT_SECTORS     72         /* 8 bytes */
#define BOOT_FAT_AT      80
#define BOOT_FAT_LENGTH  84
#define BOOT_HEAP_AT     88         /* where cluster 2 is */
#define BOOT_CLUSTERS    92
#define BOOT_ROOT        96
#define BOOT_FLAGS       106        /* 2 bytes. This and the next are not in the boot checksum */
#define BOOT_PERCENT     112        /* in use; 255: not known */
#define BOOT_SECTOR      108        /* 2^n bytes */
#define BOOT_CLUSTER     109        /* 2^n sectors */
#define BOOT_FATS        110
#define VOLUME_DIRTY     0x02

#define FAT_END          0xFFFFFFFF
#define FIRST_CLUSTER    2

#define ENTRY            32
#define IN_USE           0x80       /* without it an entry is free; 0 also ends the directory */
#define E_BITMAP         0x81
#define E_UPCASE         0x82
#define E_FILE           0x85
#define E_STREAM         0xC0
#define E_NAME           0xC1
#define NAME_CHARS       15         /* in each E_NAME */
#define NAME_MOST        255
#define SET_MOST         19         /* entries: E_FILE, E_STREAM, 17 times E_NAME */

/* E_FILE */
#define F_MORE           1          /* how many entries follow */
#define F_CHECKSUM       2
#define F_ATTRIBUTES     4
#define F_CREATED        8
#define F_MODIFIED       12
#define F_ACCESSED       16
#define F_CREATED_10MS   20
#define F_MODIFIED_10MS  21
#define F_CREATED_ZONE   22
#define F_MODIFIED_ZONE  23
#define F_ACCESSED_ZONE  24
#define ZONE_UTC         0x80
#define ATTR_DIRECTORY   0x10
#define ATTR_ARCHIVE     0x20

/* E_STREAM */
#define S_FLAGS          (ENTRY + 1)
#define S_NAME_LENGTH    (ENTRY + 3)
#define S_NAME_HASH      (ENTRY + 4)
#define S_VALID          (ENTRY + 8)    /* bytes that were ever written: the rest reads as zeros */
#define S_FIRST          (ENTRY + 20)
#define S_SIZE           (ENTRY + 24)
#define FLAG_MAY_ALLOCATE 0x01
#define FLAG_CONTIGUOUS  0x02

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

/* ---- The driver's state ----------------------------------------------------------- */

/* Clusters that belong together: a file's or a directory's. */
struct chain {
    uint32_t first;                         /* 0: none */
    bool contiguous;
};

#define PLACES 8

struct exfat_fs {
    struct blockdev *disk;
    uint32_t cluster;                       /* bytes */
    uint64_t fat_at, heap_at;               /* bytes from the disk's start */
    uint32_t clusters;                      /* numbers 2 .. clusters + 1 exist */
    uint32_t root;
    uint64_t bitmap_at;                     /* bytes; it lies in one piece */
    uint16_t *upcase;                       /* the capital of each of the 65536 characters */
    uint32_t free, search_from;
    bool read_only;
    bool dirty;                             /* changed since the last sync, and the disk says so */
    bool was_dirty;                         /* it said so when we came: only a repair may clear it */

    /* Where the last readers and writers were in files that are not contiguous, so
       that going on from there need not follow the FAT from the start. Reads run
       at the same time: hence the lock. Whatever takes clusters away clears it. */
    struct mutex lock;
    struct place { uint32_t first, index, cluster; } places[PLACES];
    uint32_t next_place;
};

/* A node's id says where its set is: which entry of the disk, counted from
   cluster 2, plus 2 (1 is the root, which has none). The top bit: its directory is
   contiguous, which says how to find the rest of a set that ends in another
   cluster. (Those that are there when a directory stops being that do not.) */
#define ID_ROOT        1
#define ID_CONTIGUOUS  (1ull << 63)

/* ---- Bytes, clusters and the FAT ------------------------------------------------------- */

static bool read_bytes(const struct exfat_fs *fs, uint64_t at, void *buffer, uint64_t length) {
    uint8_t sector[SECTOR_SIZE], *out = buffer;
    while (length > 0) {
        uint32_t start = (uint32_t)(at % SECTOR_SIZE);
        uint64_t n;
        if (start == 0 && length >= SECTOR_SIZE) {
            uint64_t count = length / SECTOR_SIZE;
            if (count > 256) count = 256;
            if (!blockdev_read(fs->disk, at / SECTOR_SIZE, (uint32_t)count, out)) return false;
            n = count * SECTOR_SIZE;
        } else {
            if (!blockdev_read(fs->disk, at / SECTOR_SIZE, 1, sector)) return false;
            n = SECTOR_SIZE - start;
            if (n > length) n = length;
            memcpy(out, sector + start, n);
        }
        at += n;
        out += n;
        length -= n;
    }
    return true;
}

/* `buffer` NULL: zeros. */
static bool write_bytes(struct exfat_fs *fs, uint64_t at, const void *buffer, uint64_t length) {
    static const uint8_t zeros[4096] = { 0 };
    uint8_t sector[SECTOR_SIZE];
    const uint8_t *in = buffer;
    while (length > 0) {
        uint32_t start = (uint32_t)(at % SECTOR_SIZE);
        uint64_t n;
        if (start == 0 && length >= SECTOR_SIZE) {
            uint64_t count = length / SECTOR_SIZE, most = in ? 256 : sizeof(zeros) / SECTOR_SIZE;
            if (count > most) count = most;
            if (!blockdev_write(fs->disk, at / SECTOR_SIZE, (uint32_t)count, in ? in : zeros)) return false;
            n = count * SECTOR_SIZE;
        } else {
            if (!blockdev_read(fs->disk, at / SECTOR_SIZE, 1, sector)) return false;
            n = SECTOR_SIZE - start;
            if (n > length) n = length;
            if (in) memcpy(sector + start, in, n);
            else memset(sector + start, 0, n);
            if (!blockdev_write(fs->disk, at / SECTOR_SIZE, 1, sector)) return false;
        }
        at += n;
        if (in) in += n;
        length -= n;
    }
    return true;
}

static bool is_cluster(const struct exfat_fs *fs, uint32_t c) {
    return c >= FIRST_CLUSTER && c - FIRST_CLUSTER < fs->clusters;
}

static uint64_t cluster_at(const struct exfat_fs *fs, uint32_t c) {
    return fs->heap_at + (uint64_t)(c - FIRST_CLUSTER) * fs->cluster;
}

/* The cluster after `c`: 0 if it is the last, or if the disk is damaged there.
   (In a contiguous chain the caller knows where the end is.) */
static uint32_t next_cluster(const struct exfat_fs *fs, uint32_t c, bool contiguous) {
    uint8_t entry[4];
    uint32_t next = c + 1;
    if (!contiguous) next = read_bytes(fs, fs->fat_at + (uint64_t)c * 4, entry, 4) ? get32(entry) : 0;
    return is_cluster(fs, next) ? next : 0;
}

static bool set_next(struct exfat_fs *fs, uint32_t c, uint32_t next) {
    uint8_t entry[4];
    put32(entry, next);
    return write_bytes(fs, fs->fat_at + (uint64_t)c * 4, entry, 4);
}

/* Cluster `index` of a chain, or 0. */
static uint32_t cluster_of(struct exfat_fs *fs, struct chain chain, uint32_t index) {
    if (!is_cluster(fs, chain.first) || index >= fs->clusters) return 0;
    if (chain.contiguous) return is_cluster(fs, chain.first + index) ? chain.first + index : 0;
    uint32_t c = chain.first, at = 0;
    mutex_lock(&fs->lock);
    struct place *mine = NULL;
    for (int i = 0; i < PLACES; i++) {
        struct place *p = &fs->places[i];
        if (p->first != chain.first) continue;
        mine = p;
        if (p->index <= index) {
            c = p->cluster;
            at = p->index;
        }
    }
    mutex_unlock(&fs->lock);
    while (at < index && c != 0) {
        c = next_cluster(fs, c, false);
        at++;
    }
    if (c != 0) {
        mutex_lock(&fs->lock);
        if (mine == NULL || mine->first != chain.first) mine = &fs->places[fs->next_place++ % PLACES];
        *mine = (struct place){ chain.first, index, c };
        mutex_unlock(&fs->lock);
    }
    return c;
}

static void forget_places(struct exfat_fs *fs) {
    mutex_lock(&fs->lock);
    memset(fs->places, 0, sizeof(fs->places));
    mutex_unlock(&fs->lock);
}

/* ---- The bitmap: which clusters are taken ---------------------------------------------- */

static bool mark(struct exfat_fs *fs, uint32_t c, bool taken) {
    uint32_t bit = c - FIRST_CLUSTER;
    uint8_t byte;
    if (!read_bytes(fs, fs->bitmap_at + bit / 8, &byte, 1)) return false;
    bool was = byte & (1 << bit % 8);
    if (was == taken) return true;
    byte ^= (uint8_t)(1 << bit % 8);
    if (!write_bytes(fs, fs->bitmap_at + bit / 8, &byte, 1)) return false;
    fs->free += taken ? -1u : 1u;
    return true;
}

/* Take a free cluster: `wanted` if it is one. 0 if there is none. */
static uint32_t take_cluster(struct exfat_fs *fs, uint32_t wanted) {
    uint8_t sector[SECTOR_SIZE];
    uint64_t have = UINT64_MAX;
    if (!is_cluster(fs, wanted)) wanted = fs->search_from;
    uint32_t bit = is_cluster(fs, wanted) ? wanted - FIRST_CLUSTER : 0;
    for (uint32_t tried = 0; tried < fs->clusters; tried++, bit = bit + 1 < fs->clusters ? bit + 1 : 0) {
        uint64_t at = fs->bitmap_at + bit / 8;
        if (at / SECTOR_SIZE != have) {
            have = at / SECTOR_SIZE;
            if (!blockdev_read(fs->disk, have, 1, sector)) return 0;
        }
        if (sector[at % SECTOR_SIZE] & (1 << bit % 8)) continue;
        if (!mark(fs, bit + FIRST_CLUSTER, true)) return 0;
        fs->search_from = bit + FIRST_CLUSTER + 1;
        return bit + FIRST_CLUSTER;
    }
    return 0;
}

static bool free_chain(struct exfat_fs *fs, struct chain chain, uint64_t bytes) {
    uint64_t count = (bytes + fs->cluster - 1) / fs->cluster;
    bool ok = true;
    forget_places(fs);
    for (uint32_t c = chain.first; is_cluster(fs, c) && count > 0; count--) {
        uint32_t next = next_cluster(fs, c, chain.contiguous);
        ok = mark(fs, c, false) && ok;
        c = next;
    }
    return ok;
}

/* Add a cluster to a chain that has `count`: right after them if that is free, so
   that the chain can stay contiguous. If it cannot, the FAT gets what we know.
   The new cluster, or 0. */
static uint32_t extend(struct exfat_fs *fs, struct chain *chain, uint32_t count) {
    uint32_t last = count ? cluster_of(fs, *chain, count - 1) : 0;
    if (count && last == 0) return 0;
    uint32_t c = take_cluster(fs, last ? last + 1 : 0);
    if (c == 0) return 0;
    if (count == 0) {
        *chain = (struct chain){ c, true };
        return c;
    }
    bool ok = true;
    if (chain->contiguous && c != last + 1) {
        for (uint32_t i = 0; ok && i + 1 < count; i++) ok = set_next(fs, chain->first + i, chain->first + i + 1);
    }
    if (ok && !(chain->contiguous && c == last + 1)) {
        ok = set_next(fs, c, FAT_END) && set_next(fs, last, c);
        if (ok) chain->contiguous = false;
    }
    if (ok) return c;
    mark(fs, c, false);
    return 0;
}

/* ---- Sets of entries ------------------------------------------------------------------------ */

/* Going through a directory's entries. */
struct cursor {
    uint32_t cluster, offset;               /* offset: in the cluster */
    bool contiguous;
    uint32_t hops;                          /* so that a chain that bites its tail ends */
};

static uint64_t cursor_at(const struct exfat_fs *fs, const struct cursor *c) {
    return cluster_at(fs, c->cluster) + c->offset;
}

static bool advance(const struct exfat_fs *fs, struct cursor *c) {
    c->offset += ENTRY;
    if (c->offset < fs->cluster) return true;
    c->offset = 0;
    c->cluster = next_cluster(fs, c->cluster, c->contiguous);
    return c->cluster != 0 && c->hops++ < fs->clusters;
}

/* A file's or directory's set, and where each entry of it is. */
struct set {
    uint8_t data[SET_MOST * ENTRY];
    uint64_t at[SET_MOST];
    uint32_t count;
    uint64_t id;
};

static uint32_t set_checksum(const uint8_t *data, uint32_t bytes) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < bytes; i++) {
        if (i == F_CHECKSUM || i == F_CHECKSUM + 1) continue;
        sum = (((sum & 1) << 15) | (sum >> 1)) + data[i];
        sum &= 0xFFFF;
    }
    return sum;
}

/* Read the set that begins at the cursor, which ends at its last entry. False if
   it is not a whole and right one. */
static bool read_set(const struct exfat_fs *fs, struct cursor *c, struct set *s) {
    s->id = ((cursor_at(fs, c) - fs->heap_at) / ENTRY + 2) | (c->contiguous ? ID_CONTIGUOUS : 0);
    s->count = 1;
    for (uint32_t i = 0; i < s->count; i++) {
        uint8_t *e = s->data + i * ENTRY;
        struct cursor next = *c;
        if (i > 0) {
            if (!advance(fs, &next)) return false;
            s->at[i] = cursor_at(fs, &next);
        } else {
            s->at[0] = cursor_at(fs, &next);
        }
        if (!read_bytes(fs, s->at[i], e, ENTRY)) return false;
        if (i == 0) {
            if (e[0] != E_FILE || e[F_MORE] < 2 || e[F_MORE] > SET_MOST - 1) return false;
            s->count = e[F_MORE] + 1u;
        } else if (e[0] != (i == 1 ? E_STREAM : E_NAME) && !(i > 2 && e[0] >= 0xE0)) {
            return false;                   /* (0xE0 and up: entries that may be passed over) */
        }
        *c = next;
    }
    uint32_t length = s->data[S_NAME_LENGTH];
    return length > 0 && (length + NAME_CHARS - 1) / NAME_CHARS + 2 <= s->count &&
           set_checksum(s->data, s->count * ENTRY) == get16(s->data + F_CHECKSUM);
}

static bool write_set(struct exfat_fs *fs, struct set *s) {
    put16(s->data + F_CHECKSUM, set_checksum(s->data, s->count * ENTRY));
    for (uint32_t i = 0; i < s->count; ) {
        uint32_t n = 1;                     /* those that lie together go in one */
        while (i + n < s->count && s->at[i + n] == s->at[i] + n * ENTRY) n++;
        if (!write_bytes(fs, s->at[i], s->data + i * ENTRY, n * ENTRY)) return false;
        i += n;
    }
    return true;
}

/* The set of a node. */
static bool set_of(const struct exfat_fs *fs, uint64_t id, struct set *s) {
    uint64_t entry = (id & ~ID_CONTIGUOUS) - 2, per_cluster = fs->cluster / ENTRY;
    if (id == ID_ROOT || entry / per_cluster >= fs->clusters) return false;
    struct cursor c = { .cluster = (uint32_t)(entry / per_cluster) + FIRST_CLUSTER,
                        .offset = (uint32_t)(entry % per_cluster) * ENTRY, .contiguous = id & ID_CONTIGUOUS };
    return read_set(fs, &c, s);
}

static struct chain chain_of(const struct set *s) {
    return (struct chain){ get32(s->data + S_FIRST), (s->data[S_FLAGS] & FLAG_CONTIGUOUS) != 0 };
}

static void set_chain(struct set *s, struct chain chain) {
    put32(s->data + S_FIRST, chain.first);
    s->data[S_FLAGS] = FLAG_MAY_ALLOCATE | (chain.first && chain.contiguous ? FLAG_CONTIGUOUS : 0);
}

static bool is_directory(const struct set *s) {
    return get16(s->data + F_ATTRIBUTES) & ATTR_DIRECTORY;
}

/* The name's characters, wherever they are in the set. */
static void name_of(const struct set *s, uint8_t text[NAME_MOST * 2]) {
    for (uint32_t i = 0; i < s->data[S_NAME_LENGTH]; i++) {
        memcpy(text + 2 * i, s->data + (2 + i / NAME_CHARS) * ENTRY + 2 + 2 * (i % NAME_CHARS), 2);
    }
}

/* A directory's clusters, from its node, and how many bytes: the root does not say. */
static bool open_directory(const struct exfat_fs *fs, uint64_t id, struct set *s, struct chain *chain, uint64_t *bytes) {
    if (id == ID_ROOT) {
        *chain = (struct chain){ fs->root, false };
        *bytes = (uint64_t)fs->clusters * fs->cluster;
        return true;
    }
    if (!set_of(fs, id, s) || !is_directory(s)) return false;
    *chain = chain_of(s);
    *bytes = get64(s->data + S_SIZE);
    return true;
}

/* Call `fn` for every set in a directory, until it returns false. */
static bool walk(const struct exfat_fs *fs, uint64_t dir, bool (*fn)(const struct exfat_fs *, const struct set *, void *),
                 void *context) {
    struct set *s = kmalloc(sizeof(*s));
    struct chain chain;
    uint64_t bytes = 0;
    bool ok = s && open_directory(fs, dir, s, &chain, &bytes);
    struct cursor c = { .cluster = ok ? chain.first : 0, .contiguous = ok && chain.contiguous };
    for (uint64_t left = bytes / ENTRY; ok && left > 0 && is_cluster(fs, c.cluster); left--) {
        uint8_t type;
        if (!read_bytes(fs, cursor_at(fs, &c), &type, 1)) ok = false;
        if (!ok || type == 0) break;
        if (type == E_FILE) {
            struct cursor from = c;
            if (read_set(fs, &from, s)) {
                if (!fn(fs, s, context)) break;
                left -= s->count - 1 < left ? s->count - 1 : left - 1;
                c = from;
            }
        }
        if (!advance(fs, &c)) break;
    }
    kfree(s);
    return ok;
}

/* ---- Names and nodes --------------------------------------------------------------------------- */

/* exFAT has no permissions: all look alike, as Linux shows them. */
static void fill_node(const struct exfat_fs *fs, const struct set *s, const char *name, size_t length, struct vfs_node *out) {
    uint32_t stamp = get32(s->data + F_MODIFIED);
    struct date_time t = {
        .year = 1980 + (int)(stamp >> 25), .month = stamp >> 21 & 15, .day = stamp >> 16 & 31,
        .hour = stamp >> 11 & 31, .minute = stamp >> 5 & 63, .second = (int)(stamp & 31) * 2,
    };
    uint32_t mtime = t.month >= 1 && t.month <= 12 && t.day >= 1 ? date_to_unix(&t) : 0;
    /* Its time zone: quarters of an hour east of UTC, 7 bits with a sign. */
    uint8_t zone = s->data[F_MODIFIED_ZONE];
    if ((zone & 0x80) && mtime) mtime -= (uint32_t)(((zone & 0x7F) ^ 0x40) - 0x40) * 900;
    bool directory = is_directory(s);
    *out = (struct vfs_node){
        .is_directory = directory, .mode = directory ? 0x4000 | 0755 : 0x8000 | 0644, .links = 1,
        .size = directory ? 0 : get64(s->data + S_SIZE), .mtime = mtime, .id = s->id, .ops = &exfat_ops, .fs = (void *)fs,
    };
    memcpy(out->name, name, name_fits(name, length));
}

struct lookup {
    uint16_t wanted[NAME_MOST];             /* in capitals */
    int length;
    const char *cut;                        /* the name as we may have shown it (name_is), if it is that long */
    struct set *found;
    bool ok;
    char text[NAME_UTF8_MAX];
    uint8_t name[NAME_MOST * 2];
};

static bool match(const struct exfat_fs *fs, const struct set *s, void *context) {
    struct lookup *l = context;
    int length = s->data[S_NAME_LENGTH];
    bool same = length == l->length;
    if (!same && !l->cut) return true;
    name_of(s, l->name);
    for (int i = 0; same && i < length; i++) same = fs->upcase[get16(l->name + 2 * i)] == l->wanted[i];
    if (!same && l->cut && length > l->length) {
        size_t bytes = name_from_utf16(l->name, (size_t)length, l->text);
        same = name_is(l->cut, strlen(l->cut), l->text, bytes);
    }
    if (!same) return true;
    *l->found = *s;
    l->ok = true;
    return false;
}

/* Find a name in a directory. */
static bool find(const struct exfat_fs *fs, uint64_t dir, const char *name, size_t length, struct set *out) {
    struct lookup *l = kmalloc(sizeof(*l));
    if (l == NULL) return false;
    char cut[VFS_NAME_MAX];
    l->ok = false;
    l->cut = NULL;
    l->found = out;
    l->length = name_to_utf16(name, length, l->wanted, NAME_MOST);
    for (int i = 0; i < l->length; i++) l->wanted[i] = fs->upcase[l->wanted[i]];
    if (length < VFS_NAME_MAX && length + 4 >= VFS_NAME_MAX) {      /* (a cut may leave out 3 bytes) */
        memcpy(cut, name, length);
        cut[length] = '\0';
        l->cut = cut;
    }
    if (l->length > 0) walk(fs, dir, match, l);
    bool ok = l->ok;
    kfree(l);
    return ok;
}

struct listing {
    vfs_visit visit;
    void *context;
    char text[NAME_UTF8_MAX];
    uint8_t name[NAME_MOST * 2];
};

static bool list_one(const struct exfat_fs *fs, const struct set *s, void *context) {
    struct listing *l = context;
    struct vfs_node node;
    name_of(s, l->name);
    size_t length = name_from_utf16(l->name, s->data[S_NAME_LENGTH], l->text);
    fill_node(fs, s, l->text, length, &node);
    return l->visit(&node, l->context);
}

/* ---- Before and after changes --------------------------------------------------------------------- */

static bool set_dirty(struct exfat_fs *fs, bool dirty) {
    uint8_t boot[SECTOR_SIZE];
    if (!blockdev_read(fs->disk, 0, 1, boot)) return false;
    uint32_t flags = get16(boot + BOOT_FLAGS);
    put16(boot + BOOT_FLAGS, dirty ? flags | VOLUME_DIRTY : flags & ~(uint32_t)VOLUME_DIRTY);
    if (!dirty) boot[BOOT_PERCENT] = (uint8_t)((uint64_t)(fs->clusters - fs->free) * 100 / fs->clusters);
    return blockdev_write(fs->disk, 0, 1, boot);
}

/* Say on the disk that it is being changed, before the first change after a sync. */
static bool begin_change(struct exfat_fs *fs) {
    if (fs->read_only || fs->disk->read_only) return false;
    if (!fs->dirty) {
        if (!set_dirty(fs, true) || !blockdev_flush(fs->disk)) return false;
        fs->dirty = true;
    }
    return true;
}

static bool exfat_sync(void *instance) {
    struct exfat_fs *fs = instance;
    if (fs->read_only || !fs->dirty) return true;
    if (!blockdev_flush(fs->disk)) return false;
    if (!fs->was_dirty && (!set_dirty(fs, false) || !blockdev_flush(fs->disk))) return false;
    fs->dirty = false;
    return true;
}

static void exfat_unmount(void *instance) {
    struct exfat_fs *fs = instance;
    exfat_sync(fs);
    kfree(fs->upcase);
    kfree(fs);
}

static void stamp_time(struct set *s, bool created) {
    struct date_time t;
    rtc_read(&t);
    uint32_t now = (uint32_t)(t.year - 1980) << 25 | (uint32_t)t.month << 21 | (uint32_t)t.day << 16 |
                   (uint32_t)t.hour << 11 | (uint32_t)t.minute << 5 | (uint32_t)t.second / 2;
    put32(s->data + F_MODIFIED, now);
    put32(s->data + F_ACCESSED, now);
    s->data[F_MODIFIED_10MS] = (uint8_t)(t.second % 2 * 100);
    s->data[F_MODIFIED_ZONE] = s->data[F_ACCESSED_ZONE] = ZONE_UTC;
    if (!created) return;
    put32(s->data + F_CREATED, now);
    s->data[F_CREATED_10MS] = s->data[F_MODIFIED_10MS];
    s->data[F_CREATED_ZONE] = ZONE_UTC;
}

/* ---- Making and taking away names ----------------------------------------------------------------------- */

static bool allowed(uint16_t c) {
    static const char not[] = "\"*/:<>?\\|";
    if (c < 32) return false;
    for (const char *p = not; *p; p++) if (c == (uint8_t)*p) return false;
    return true;
}

/* Put a name into a set, which gets as many entries as it needs. False if exFAT
   does not allow it. */
static bool set_name(const struct exfat_fs *fs, struct set *s, const char *name, size_t length) {
    uint16_t *text = kmalloc(NAME_MOST * sizeof(*text));
    int n = text ? name_to_utf16(name, length, text, NAME_MOST) : -1;
    bool ok = n > 0 && name[length - 1] != '.' && name[length - 1] != ' ';     /* Windows cannot open those */
    for (int i = 0; ok && i < n; i++) ok = allowed(text[i]);
    if (ok) {
        uint32_t hash = 0;
        s->count = 2 + ((uint32_t)n + NAME_CHARS - 1) / NAME_CHARS;
        memset(s->data + 2 * ENTRY, 0, sizeof(s->data) - 2 * ENTRY);
        for (uint32_t i = 2; i < s->count; i++) s->data[i * ENTRY] = E_NAME;
        for (int i = 0; i < n; i++) {
            put16(s->data + (2 + i / NAME_CHARS) * ENTRY + 2 + 2 * (i % NAME_CHARS), text[i]);
            uint32_t big = fs->upcase[text[i]];
            hash = ((hash << 15 | hash >> 1) + (big & 0xFF)) & 0xFFFF;
            hash = ((hash << 15 | hash >> 1) + (big >> 8)) & 0xFFFF;
        }
        s->data[F_MORE] = (uint8_t)(s->count - 1);
        s->data[S_NAME_LENGTH] = (uint8_t)n;
        put16(s->data + S_NAME_HASH, hash);
    }
    kfree(text);
    return ok;
}

/* Give a directory one more cluster, all free entries. Its own set says how long
   it is now; the root has none. */
static uint32_t grow_directory(struct exfat_fs *fs, uint64_t dir, struct chain *chain, uint32_t count) {
    uint32_t c = extend(fs, chain, count);
    if (c == 0 || !write_bytes(fs, cluster_at(fs, c), NULL, fs->cluster)) return 0;
    if (dir == ID_ROOT) {
        /* It cannot say that it is contiguous: extend may have left the FAT alone. */
        return !chain->contiguous ? c : 0;
    }
    struct set *own = kmalloc(sizeof(*own));
    bool ok = own && set_of(fs, dir, own);
    if (ok) {
        uint64_t bytes = (uint64_t)(count + 1) * fs->cluster;
        set_chain(own, *chain);
        put64(own->data + S_SIZE, bytes);
        put64(own->data + S_VALID, bytes);
        ok = write_set(fs, own);
    }
    kfree(own);
    return ok ? c : 0;
}

/* Find room for a set in a directory, and write it there. */
static bool add_set(struct exfat_fs *fs, uint64_t dir, struct set *s) {
    struct set *own = kmalloc(sizeof(*own));
    struct chain chain;
    uint64_t bytes;
    bool ok = own && open_directory(fs, dir, own, &chain, &bytes);
    kfree(own);
    if (!ok) return false;
    uint32_t have = 0, clusters = 0;                        /* free entries in a row so far */
    uint32_t cluster = chain.first, limit = (uint32_t)(bytes / fs->cluster);
    bool ended = false;                                     /* after a 0 there is nothing */
    for (;;) {
        if (clusters == limit || !is_cluster(fs, cluster)) {
            cluster = grow_directory(fs, dir, &chain, clusters);
            if (cluster == 0) return false;
            limit = clusters + 1;
        }
        for (uint32_t offset = 0; offset < fs->cluster; offset += ENTRY) {
            uint8_t type = 0;
            uint64_t at = cluster_at(fs, cluster) + offset;
            if (!ended && !read_bytes(fs, at, &type, 1)) return false;
            if (type == 0) ended = true;
            if (type & IN_USE) {
                have = 0;
                continue;
            }
            s->at[have++] = at;
            if (have < s->count) continue;
            s->id = ((s->at[0] - fs->heap_at) / ENTRY + 2) | (chain.contiguous ? ID_CONTIGUOUS : 0);
            return write_set(fs, s);
        }
        clusters++;
        cluster = clusters < limit ? next_cluster(fs, cluster, chain.contiguous) : 0;
        if (dir == ID_ROOT && cluster == 0) limit = clusters;
    }
}

static bool drop_set(struct exfat_fs *fs, struct set *s) {
    for (uint32_t i = 0; i < s->count; i++) {
        uint8_t type = s->data[i * ENTRY] & (uint8_t)~IN_USE;
        if (!write_bytes(fs, s->at[i], &type, 1)) return false;
    }
    return true;
}

/* ---- The VFS operations ------------------------------------------------------------------------------------ */

static void exfat_root(void *instance, struct vfs_node *out) {
    *out = (struct vfs_node){ .name = "/", .is_directory = true, .mode = 0x4000 | 0755, .links = 1,
                              .id = ID_ROOT, .ops = &exfat_ops, .fs = instance };
}

static bool exfat_lookup(const struct vfs_node *dir, const char *name, size_t length, struct vfs_node *out) {
    struct set *s = kmalloc(sizeof(*s));
    bool ok = s && find(dir->fs, dir->id, name, length, s);
    if (ok) fill_node(dir->fs, s, name, length, out);
    kfree(s);
    return ok;
}

static void exfat_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    struct listing *l = kmalloc(sizeof(*l));
    if (l == NULL) return;
    l->visit = visit;
    l->context = context;
    walk(dir->fs, dir->id, list_one, l);
    kfree(l);
}

/* Read or write (never both: `out` or `in` is NULL; both NULL: write zeros) part of a
   chain that has all the clusters for it. How much was done. */
static uint64_t transfer(struct exfat_fs *fs, struct chain chain, uint64_t offset, uint8_t *out, const uint8_t *in,
                         uint64_t length) {
    uint64_t done = 0;
    while (done < length) {
        uint64_t at = offset + done, n = fs->cluster - at % fs->cluster;
        uint32_t c = at / fs->cluster < fs->clusters ? cluster_of(fs, chain, (uint32_t)(at / fs->cluster)) : 0;
        if (n > length - done) n = length - done;
        if (c == 0) break;
        at = cluster_at(fs, c) + at % fs->cluster;
        if (!(out ? read_bytes(fs, at, out + done, n) : write_bytes(fs, at, in ? in + done : NULL, n))) break;
        done += n;
    }
    return done;
}

static int64_t exfat_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    struct exfat_fs *fs = file->fs;
    struct set *s = kmalloc(sizeof(*s));
    int64_t result = -1;
    if (s && set_of(fs, file->id, s) && !is_directory(s)) {
        uint64_t size = get64(s->data + S_SIZE), valid = get64(s->data + S_VALID);
        if (offset >= size) length = 0;
        else if (length > size - offset) length = size - offset;
        uint64_t written = offset < valid ? valid - offset : 0;
        if (written > length) written = length;
        if (transfer(fs, chain_of(s), offset, buffer, NULL, written) == written) {
            memset((uint8_t *)buffer + written, 0, length - written);
            result = (int64_t)length;
        }
    }
    kfree(s);
    return result;
}

static bool exfat_create(const struct vfs_node *dir, const char *name, size_t length, bool directory,
                         struct vfs_node *out) {
    struct exfat_fs *fs = dir->fs;
    struct set *s = kmalloc(sizeof(*s));
    if (s == NULL || !begin_change(fs)) {
        kfree(s);
        return false;
    }
    memset(s, 0, sizeof(*s));
    s->data[0] = E_FILE;
    s->data[ENTRY] = E_STREAM;
    put16(s->data + F_ATTRIBUTES, directory ? ATTR_DIRECTORY : ATTR_ARCHIVE);
    stamp_time(s, true);
    struct chain chain = { 0, false };
    bool ok = set_name(fs, s, name, length);
    if (ok && directory) {
        uint32_t c = extend(fs, &chain, 0);
        ok = c != 0 && write_bytes(fs, cluster_at(fs, c), NULL, fs->cluster);
        put64(s->data + S_SIZE, fs->cluster);
        put64(s->data + S_VALID, fs->cluster);
    }
    set_chain(s, chain);
    ok = ok && add_set(fs, dir->id, s);
    if (ok) fill_node(fs, s, name, length, out);
    else if (chain.first) free_chain(fs, chain, fs->cluster);
    kfree(s);
    return ok;
}

static int64_t exfat_write(struct vfs_node *file, uint64_t offset, const void *buffer, uint64_t length) {
    struct exfat_fs *fs = file->fs;
    struct set *s = kmalloc(sizeof(*s));
    int64_t result = -1;
    if (s == NULL || !begin_change(fs) || !set_of(fs, file->id, s) || is_directory(s)) goto out;
    uint64_t size = get64(s->data + S_SIZE), valid = get64(s->data + S_VALID);
    if (valid > size) goto out;                             /* damaged */
    if (offset == VFS_APPEND) offset = size;
    uint64_t most = (uint64_t)fs->clusters * fs->cluster;
    if (offset > most || length > most - offset) goto out;  /* more than the disk holds */
    /* First the clusters it lacks: as many as there are. */
    struct chain chain = chain_of(s);
    uint64_t end = offset + length, count = (size + fs->cluster - 1) / fs->cluster;
    if (length == 0) end = size;
    for (; count * fs->cluster < end; count++) {
        if (extend(fs, &chain, (uint32_t)count) == 0) break;
    }
    uint64_t room = count * fs->cluster;
    if (end > room) end = room;
    /* Then what lies between what was ever written and here, and then the data. */
    uint64_t done = 0;
    bool ok = true;
    if (end > offset) {
        if (offset > valid) ok = transfer(fs, chain, valid, NULL, NULL, offset - valid) == offset - valid;
        if (ok) done = transfer(fs, chain, offset, NULL, buffer, end - offset < length ? end - offset : length);
        if (done > 0 && offset + done > valid) valid = offset + done;
    }
    uint64_t new_size = valid > size ? valid : size;
    /* Clusters after the end, which nobody would know of: give them back. */
    uint64_t needed = (new_size + fs->cluster - 1) / fs->cluster;
    if (needed < count) {
        uint32_t c = cluster_of(fs, chain, (uint32_t)needed);
        uint32_t last = needed ? cluster_of(fs, chain, (uint32_t)needed - 1) : 0;
        free_chain(fs, (struct chain){ c, chain.contiguous }, (count - needed) * fs->cluster);
        if (last && !chain.contiguous) set_next(fs, last, FAT_END);
        if (needed == 0) chain = (struct chain){ 0, false };
    }
    set_chain(s, chain);
    put64(s->data + S_SIZE, new_size);
    put64(s->data + S_VALID, valid);
    put16(s->data + F_ATTRIBUTES, get16(s->data + F_ATTRIBUTES) | ATTR_ARCHIVE);
    stamp_time(s, false);
    if (!write_set(fs, s) || !ok) goto out;
    file->size = new_size;
    struct vfs_node now;
    fill_node(fs, s, "", 0, &now);
    file->mtime = now.mtime;
    result = done > 0 || length == 0 ? (int64_t)done : -1;
out:
    kfree(s);
    return result;
}

static bool exfat_truncate(struct vfs_node *file) {
    struct exfat_fs *fs = file->fs;
    struct set *s = kmalloc(sizeof(*s));
    bool ok = s && begin_change(fs) && set_of(fs, file->id, s) && !is_directory(s);
    if (ok) {
        struct chain chain = chain_of(s);
        uint64_t size = get64(s->data + S_SIZE);
        set_chain(s, (struct chain){ 0, false });
        put64(s->data + S_SIZE, 0);
        put64(s->data + S_VALID, 0);
        stamp_time(s, false);
        ok = write_set(fs, s) && free_chain(fs, chain, size);
    }
    if (ok) file->size = 0;
    kfree(s);
    return ok;
}

static bool found_any(const struct exfat_fs *fs, const struct set *s, void *context) {
    (void)fs;
    (void)s;
    *(bool *)context = true;
    return false;
}

static bool exfat_remove(const struct vfs_node *dir, const char *name, size_t length) {
    struct exfat_fs *fs = dir->fs;
    struct set *s = kmalloc(sizeof(*s));
    bool ok = s && begin_change(fs) && find(fs, dir->id, name, length, s);
    if (ok && is_directory(s)) {
        bool full = false;
        ok = walk(fs, s->id, found_any, &full) && !full;
    }
    ok = ok && drop_set(fs, s) && free_chain(fs, chain_of(s), get64(s->data + S_SIZE));
    kfree(s);
    return ok;
}

static bool exfat_rename(const struct vfs_node *from, const char *name, size_t length, const struct vfs_node *to,
                         const char *new_name, size_t new_length) {
    struct exfat_fs *fs = from->fs;
    struct set *old = kmalloc(sizeof(*old)), *s = kmalloc(sizeof(*s));
    bool ok = old && s && begin_change(fs) && find(fs, from->id, name, length, old);
    if (ok) {
        *s = *old;
        ok = set_name(fs, s, new_name, new_length) && add_set(fs, to->id, s);
    }
    ok = ok && drop_set(fs, old);
    kfree(old);
    kfree(s);
    return ok;
}

static bool exfat_usage(void *instance, struct vfs_usage *out) {
    const struct exfat_fs *fs = instance;
    out->block_size = fs->cluster;
    out->blocks = fs->clusters;
    out->free = fs->free;
    out->read_only = fs->read_only || blockdev_disk(fs->disk, &(uint64_t){ 0 })->read_only;
    return true;
}

/* No file_key: whoever writes has the file system alone, so what is above needs no
   locks but the one for `places`. */
const struct vfs_ops exfat_ops = {
    .type = "exfat", .root = exfat_root, .lookup = exfat_lookup, .list = exfat_list, .read = exfat_read,
    .create = exfat_create, .write = exfat_write, .truncate = exfat_truncate, .remove = exfat_remove,
    .rename = exfat_rename, .sync = exfat_sync, .unmount = exfat_unmount, .usage = exfat_usage, .shared_reads = true,
};

/* ---- Mounting --------------------------------------------------------------------------------------------------- */

/* The table of capitals: 65536 characters, where 0xFFFF N means "the next N are
   their own". */
static bool load_upcase(struct exfat_fs *fs, uint32_t first, uint64_t bytes, uint32_t checksum) {
    if (bytes == 0 || bytes > 65536 * 2 || (bytes & 1)) return false;
    uint8_t *packed = kmalloc(bytes);
    fs->upcase = kmalloc(65536 * sizeof(*fs->upcase));
    bool ok = packed && fs->upcase && transfer(fs, (struct chain){ first, false }, 0, packed, NULL, bytes) == bytes;
    if (ok) {
        uint32_t sum = 0, n = 0;
        for (uint64_t i = 0; i < bytes; i++) sum = (sum << 31 | sum >> 1) + packed[i];
        ok = sum == checksum;
        for (uint32_t i = 0; i < 65536; i++) fs->upcase[i] = (uint16_t)i;
        for (uint64_t i = 0; ok && i < bytes; i += 2) {
            uint16_t c = get16(packed + i);
            if (c == 0xFFFF && i + 2 < bytes) {
                i += 2;
                n += get16(packed + i);
            } else if (n < 65536) {
                fs->upcase[n++] = c;
            }
        }
    }
    kfree(packed);
    return ok;
}

/* The bitmap: it must lie in one piece, as every system makes it, and we count
   what is free. */
static bool load_bitmap(struct exfat_fs *fs, uint32_t first, uint64_t bytes) {
    if (!is_cluster(fs, first) || bytes < ((uint64_t)fs->clusters + 7) / 8) return false;
    uint64_t count = (bytes + fs->cluster - 1) / fs->cluster;
    if (count > fs->clusters - (first - FIRST_CLUSTER)) return false;
    for (uint32_t i = 0; i + 1 < count; i++) if (next_cluster(fs, first + i, false) != first + i + 1) return false;
    fs->bitmap_at = cluster_at(fs, first);
    uint8_t *data = kmalloc(4096);
    bool ok = data != NULL;
    for (uint32_t c = 0; ok && c < fs->clusters; c += 4096 * 8) {
        uint32_t left = fs->clusters - c, n = left < 4096 * 8 ? left : 4096 * 8;
        ok = read_bytes(fs, fs->bitmap_at + c / 8, data, (n + 7) / 8);
        for (uint32_t i = 0; ok && i < n; i++) if (!(data[i / 8] & (1 << i % 8))) fs->free++;
    }
    kfree(data);
    return ok;
}

/* The two are entries of the root directory, most often its first. */
static bool load_tables(struct exfat_fs *fs) {
    struct cursor c = { .cluster = fs->root };
    bool have_bitmap = false;
    do {
        uint8_t e[ENTRY];
        if (!read_bytes(fs, cursor_at(fs, &c), e, ENTRY) || e[0] == 0) break;
        if (e[0] == E_BITMAP && !have_bitmap && !(e[1] & 1)) {
            if (!load_bitmap(fs, get32(e + 20), get64(e + 24))) return false;
            have_bitmap = true;
        } else if (e[0] == E_UPCASE && fs->upcase == NULL) {
            if (!load_upcase(fs, get32(e + 20), get64(e + 24), get32(e + 4))) return false;
        }
        if (have_bitmap && fs->upcase) return true;
    } while (advance(fs, &c));
    return false;
}

void *exfat_open(struct blockdev *disk, bool writable) {
    uint8_t boot[SECTOR_SIZE];
    if (!blockdev_read(disk, 0, 1, boot) || memcmp(boot + 3, "EXFAT   ", 8) != 0) return NULL;
    struct exfat_fs *fs = kmalloc(sizeof(*fs));
    if (fs == NULL) return NULL;
    memset(fs, 0, sizeof(*fs));
    fs->disk = disk;
    fs->read_only = !writable;
    const char *problem = "its boot sector is damaged";
    uint32_t sector_shift = boot[BOOT_SECTOR], cluster_shift = boot[BOOT_CLUSTER];
    if (sector_shift < 9 || sector_shift > 12 || cluster_shift > 25 - sector_shift) goto fail;
    uint64_t sectors = get64(boot + BOOT_SECTORS), fat_length = get32(boot + BOOT_FAT_LENGTH);
    uint64_t heap = get32(boot + BOOT_HEAP_AT), fat = get32(boot + BOOT_FAT_AT);
    fs->cluster = 1u << (sector_shift + cluster_shift);
    fs->clusters = get32(boot + BOOT_CLUSTERS);
    fs->root = get32(boot + BOOT_ROOT);
    fs->fat_at = fat << sector_shift;
    fs->heap_at = heap << sector_shift;
    if (sectors == 0 || sectors > disk->sectors >> (sector_shift - 9) || fat == 0 || fat + fat_length > heap || heap >= sectors ||
        fs->clusters == 0 || fs->clusters > (sectors - heap) >> cluster_shift ||
        ((uint64_t)fs->clusters + FIRST_CLUSTER) * 4 > fat_length << sector_shift || !is_cluster(fs, fs->root)) goto fail;
    fs->search_from = FIRST_CLUSTER;
    problem = "its tables are damaged";
    if (!load_tables(fs)) goto fail;
    if (boot[BOOT_FATS] != 1 && !fs->read_only) {
        kprintf("exfat: %s has two FATs: mounting it read-only\n", disk->name);
        fs->read_only = true;
    }
    fs->was_dirty = get16(boot + BOOT_FLAGS) & VOLUME_DIRTY;
    if (fs->was_dirty) kprintf("exfat: %s was not cleanly unmounted: Windows or fsck.exfat can check it\n", disk->name);
    return fs;

fail:
    kprintf("exfat: %s: %s\n", disk->name, problem);
    kfree(fs->upcase);
    kfree(fs);
    return NULL;
}
