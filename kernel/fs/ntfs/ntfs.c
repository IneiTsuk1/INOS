#include "ntfs.h"
#include "blockdev.h"
#include "heap.h"
#include "path.h"
#include "print.h"
#include "string.h"

/* ---- What is on the disk ----------------------------------------------------
   Everything is a file, also the list of all files: the master file table, or
   MFT, whose records of (mostly) 1 KiB each describe one file. A record is a
   list of attributes: the name, the times, and the content, which is either in
   the record itself or in runs of clusters. Little-endian. */

#define RECORD_MFT      0           /* the MFT itself */
#define RECORD_VOLUME   3
#define RECORD_ROOT     5           /* the root directory */
#define RECORD_BITMAP   6           /* a bit for each cluster in use */
#define FIRST_USER_RECORD 24        /* those before it are the file system's own, and hidden */

#define ATTR_STANDARD   0x10        /* times and flags */
#define ATTR_LIST       0x20        /* of a file with more attributes than fit in one record */
#define ATTR_NAME       0x30
#define ATTR_VOLUME     0x70
#define ATTR_DATA       0x80
#define ATTR_INDEX_ROOT 0x90        /* a directory's entries: the top of their tree */
#define ATTR_INDEX      0xA0        /* and its other nodes */
#define ATTR_BITMAP     0xB0        /* which of those are in use */
#define ATTR_REPARSE    0xC0        /* "look elsewhere": a link, or a file that a program keeps */
#define ATTR_END        0xFFFFFFFF

/* A record. */
#define REC_FIRST_ATTR  20
#define REC_FLAGS       22
#define REC_USED        24
#define REC_BASE        32          /* the record this one belongs to, or 0 */
#define REC_LINKS       18
#define REC_IN_USE      0x01
#define REC_DIRECTORY   0x02

/* An attribute. */
#define AT_TYPE         0
#define AT_LENGTH       4
#define AT_NONRESIDENT  8
#define AT_NAME_LENGTH  9
#define AT_NAME_OFFSET  10
#define AT_FLAGS        12
#define AT_VALUE_LENGTH 16          /* resident */
#define AT_VALUE_OFFSET 20
#define AT_FIRST_VCN    16          /* not resident */
#define AT_LAST_VCN     24
#define AT_RUNS_OFFSET  32
#define AT_UNIT         34          /* compressed: 2^n clusters are packed together */
#define AT_SIZE         48
#define AT_VALID        56          /* what is after this many bytes was never written */
#define AT_COMPRESSED   0x00FF
#define AT_ENCRYPTED    0x4000

#define STD_MODIFIED    8
#define STD_FLAGS       32
#define FLAG_REPARSE    0x400
/* Files of OneDrive and the like: 16 kinds that differ in one digit. */
#define REPARSE_CLOUD(tag) (((tag) & 0xFFFF0FFF) == 0x9000001A)

/* A name, in ATTR_NAME and in a directory's entries. */
#define NAME_MODIFIED   16
#define NAME_SIZE       48
#define NAME_FLAGS      56
#define NAME_LENGTH     64
#define NAME_KIND       65
#define NAME_TEXT       66
#define NAME_KIND_DOS   2           /* an 8.3 name for a file that has a longer one too */
#define NAME_DIRECTORY  0x10000000

#define ENTRY_REF       0
#define ENTRY_LENGTH    8
#define ENTRY_NAME_BYTES 10
#define ENTRY_FLAGS     12
#define ENTRY_NAME      16
#define ENTRY_LAST      0x02

#define BLOCK_UNIT      4096        /* a compressed unit is made of pieces of this */
#define MAX_RECORD      4096
#define MAX_INDEX_BLOCK 65536
#define MAX_CLUSTER     65536
#define MAX_EXTENTS     1000000     /* runs of one file: 24 MB of memory */

#define REF_RECORD(ref) ((ref) & 0xFFFFFFFFFFFFull)

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }
static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

/* ---- The driver's state ------------------------------------------------------- */

/* Clusters that follow each other: `count` of them, from number `vcn` of the
   file on, at `lcn` on the disk, or nowhere (a hole). */
struct run {
    uint64_t vcn, count, lcn;
};
#define HOLE UINT64_MAX

/* The content of an attribute, wherever its parts are. */
struct stream {
    uint8_t *resident;                      /* the content itself, or NULL: */
    struct run *runs;
    uint32_t count, room;
    uint64_t size, valid;
    uint32_t unit;                          /* clusters packed together; 0: not compressed */
    bool found, encrypted;
};

/* One mounted file system. It does not change once it is open, so readers need
   no locks. */
struct ntfs_fs {
    struct blockdev *disk;
    uint32_t cluster, record, index_block;  /* sizes in bytes */
    uint64_t clusters;
    struct stream mft;
    uint64_t free_clusters;
};

static void stream_free(struct stream *s) {
    kfree(s->resident);
    kfree(s->runs);
    memset(s, 0, sizeof(*s));
}

/* ---- Reading streams --------------------------------------------------------------- */

static bool read_bytes(const struct ntfs_fs *fs, uint64_t at, uint8_t *out, uint64_t length) {
    uint8_t sector[SECTOR_SIZE];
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

/* The run with cluster `vcn`, or NULL. They are in order. */
static const struct run *run_at(const struct stream *s, uint64_t vcn) {
    uint32_t low = 0, high = s->count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        const struct run *r = &s->runs[middle];
        if (vcn < r->vcn) high = middle;
        else if (vcn - r->vcn >= r->count) low = middle + 1;
        else return r;
    }
    return NULL;
}

/* Bytes of the clusters themselves, packed or not. Holes are zeros. */
static bool read_clusters(const struct ntfs_fs *fs, const struct stream *s, uint64_t offset, uint8_t *out,
                          uint64_t length) {
    while (length > 0) {
        const struct run *r = run_at(s, offset / fs->cluster);
        if (r == NULL) return false;                        /* the disk says nothing of it: damaged */
        uint64_t into = offset - r->vcn * fs->cluster, n = r->count * fs->cluster - into;
        if (n > length) n = length;
        if (r->lcn == HOLE) memset(out, 0, n);
        else if (!read_bytes(fs, r->lcn * fs->cluster + into, out, n)) return false;
        offset += n;
        out += n;
        length -= n;
    }
    return true;
}

/* Unpack LZNT1: pieces that each give 4 KiB, or less at the end. A piece is
   a list of single bytes and of "copy N bytes from D back", 8 of them after a
   byte that says which is which. False if it makes no sense. */
static bool unpack(const uint8_t *in, uint32_t in_size, uint8_t *out, uint32_t out_size) {
    uint32_t at = 0;
    for (uint32_t base = 0; base < out_size; base += BLOCK_UNIT) {
        uint32_t header = at + 2 <= in_size ? get16(in + at) : 0;
        if (header == 0) {                                  /* the end: the rest is zeros */
            memset(out + base, 0, out_size - base);
            return true;
        }
        at += 2;
        uint32_t end = at + (header & 0xFFF) + 1, n = 0;
        if (end > in_size) return false;
        if (!(header & 0x8000)) {                           /* as it is */
            n = end - at;
            if (n > BLOCK_UNIT) return false;
            memcpy(out + base, in + at, n);
            at = end;
        }
        while (at < end) {
            uint8_t kinds = in[at++];
            for (int bit = 0; bit < 8 && at < end; bit++, kinds >>= 1) {
                if (!(kinds & 1)) {
                    if (n == BLOCK_UNIT) return false;
                    out[base + n++] = in[at++];
                    continue;
                }
                if (at + 2 > end || n == 0) return false;
                uint32_t pair = get16(in + at), back_bits = 4;
                at += 2;
                /* The further into the piece, the more bits the distance has. */
                while (back_bits < 12 && (n - 1) >> back_bits) back_bits++;
                uint32_t back = (pair >> (16 - back_bits)) + 1, count = (pair & (0xFFFFu >> back_bits)) + 3;
                if (back > n || count > BLOCK_UNIT - n) return false;
                for (; count > 0; count--, n++) out[base + n] = out[base + n - back];
            }
        }
        memset(out + base + n, 0, BLOCK_UNIT - n);
    }
    return true;
}

/* Part of a compressed stream. Each unit of (mostly) 16 clusters is packed by
   itself: one that has all its clusters was not worth it, one with none is
   zeros, and the clusters that a packed one saved are holes at its end. */
static bool read_packed(const struct ntfs_fs *fs, const struct stream *s, uint64_t offset, uint8_t *out,
                        uint64_t length) {
    uint32_t unit = s->unit * fs->cluster;
    uint8_t *packed = kmalloc(unit), *plain = kmalloc(unit);
    bool ok = packed && plain;
    while (ok && length > 0) {
        uint64_t first = offset / unit * s->unit;
        uint32_t start = (uint32_t)(offset % unit), n = unit - start, have = 0;
        if (n > length) n = (uint32_t)length;
        while (have < s->unit) {
            const struct run *r = run_at(s, first + have);
            if (r == NULL || r->lcn == HOLE) break;
            uint64_t more = r->count - (first + have - r->vcn);
            have += more < s->unit - have ? (uint32_t)more : s->unit - have;
        }
        if (have == 0) {
            ok = run_at(s, first) != NULL;
            memset(out, 0, n);
        } else if (have == s->unit) {
            ok = read_clusters(fs, s, offset, out, n);
        } else {
            ok = read_clusters(fs, s, first * fs->cluster, packed, (uint64_t)have * fs->cluster) &&
                 unpack(packed, have * fs->cluster, plain, unit);
            if (ok) memcpy(out, plain + start, n);
        }
        offset += n;
        out += n;
        length -= n;
    }
    kfree(packed);
    kfree(plain);
    return ok;
}

/* Part of a stream that is inside its size. */
static bool stream_read(const struct ntfs_fs *fs, const struct stream *s, uint64_t offset, void *buffer,
                        uint64_t length) {
    uint8_t *out = buffer;
    if (s->encrypted || offset > s->size || length > s->size - offset) return false;
    if (s->resident) {
        memcpy(out, s->resident + offset, length);
        return true;
    }
    uint64_t written = offset < s->valid ? s->valid - offset : 0;
    if (written > length) written = length;
    memset(out + written, 0, length - written);
    if (written == 0) return true;
    return s->unit ? read_packed(fs, s, offset, out, written) : read_clusters(fs, s, offset, out, written);
}

/* ---- Records ------------------------------------------------------------------------- */

/* Records and index blocks end each of their sectors with a check number, and
   keep what belongs there at the front: so one that was only half written is
   noticed. Put it back. */
static bool fix_up(uint8_t *data, uint32_t size, const char *magic) {
    if (memcmp(data, magic, 4) != 0) return false;
    uint32_t at = get16(data + 4), count = get16(data + 6);
    if (count != size / SECTOR_SIZE + 1 || (at & 1) || at + 2 * count > size) return false;
    for (uint32_t i = 1; i < count; i++) {
        uint8_t *end = data + i * SECTOR_SIZE - 2;
        if (memcmp(end, data + at, 2) != 0) return false;
        memcpy(end, data + at + 2 * i, 2);
    }
    return true;
}

/* A record of the MFT, in memory of its own: NULL if there is none. */
static uint8_t *load_record(const struct ntfs_fs *fs, uint64_t number) {
    if (number >= fs->mft.size / fs->record) return NULL;
    uint8_t *r = kmalloc(fs->record);
    if (r == NULL) return NULL;
    if (stream_read(fs, &fs->mft, number * fs->record, r, fs->record) && fix_up(r, fs->record, "FILE") &&
        (get16(r + REC_FLAGS) & REC_IN_USE)) return r;
    kfree(r);
    return NULL;
}

/* The attribute after `a` (NULL: the first), or NULL. What it says about its
   own size is checked here, so that the rest can go by it. */
static const uint8_t *next_attribute(const struct ntfs_fs *fs, const uint8_t *record, const uint8_t *a) {
    uint32_t at = a ? (uint32_t)(a - record) + get32(a + AT_LENGTH) : get16(record + REC_FIRST_ATTR);
    if ((at & 3) || at + 24 > fs->record || get32(record + at) == ATTR_END) return NULL;
    uint32_t length = get32(record + at + AT_LENGTH);
    if (length < 24 || (length & 7) || length > fs->record - at) return NULL;
    a = record + at;
    if (a[AT_NONRESIDENT]) return length >= 64 ? a : NULL;
    uint32_t value = get32(a + AT_VALUE_LENGTH), offset = get16(a + AT_VALUE_OFFSET);
    return offset <= length && value <= length - offset ? a : NULL;
}

/* Is that its name? The unnamed ATTR_DATA is the file's content; a directory's
   tree is called $I30. */
static bool has_name(const uint8_t *a, const char *name) {
    uint32_t length = a[AT_NAME_LENGTH], at = get16(a + AT_NAME_OFFSET);
    if (length != strlen(name) || at + 2 * length > get32(a + AT_LENGTH)) return false;
    for (uint32_t i = 0; i < length; i++) if (get16(a + at + 2 * i) != (uint8_t)name[i]) return false;
    return true;
}

static const uint8_t *find_attribute(const struct ntfs_fs *fs, const uint8_t *record, uint32_t type, const char *name) {
    const uint8_t *a = NULL;
    while ((a = next_attribute(fs, record, a)) != NULL) if (get32(a) == type && has_name(a, name)) return a;
    return NULL;
}

/* The content of a resident attribute with at least `least` bytes, else NULL. */
static const uint8_t *value_of(const uint8_t *a, uint32_t least) {
    return a && !a[AT_NONRESIDENT] && get32(a + AT_VALUE_LENGTH) >= least ? a + get16(a + AT_VALUE_OFFSET) : NULL;
}

static bool add_run(struct stream *s, uint64_t vcn, uint64_t count, uint64_t lcn) {
    if (s->count == s->room) {
        uint32_t room = s->room ? 2 * s->room : 8;
        struct run *more = s->count < MAX_EXTENTS ? kmalloc(room * sizeof(*more)) : NULL;
        if (more == NULL) return false;
        if (s->count) memcpy(more, s->runs, s->count * sizeof(*more));
        kfree(s->runs);
        s->runs = more;
        s->room = room;
    }
    s->runs[s->count++] = (struct run){ vcn, count, lcn };
    return true;
}

/* Add what one attribute (a part of the stream) holds. Runs are packed: a byte
   with the sizes of two numbers, how many clusters, and where, counted from
   the last run. */
static bool add_part(const struct ntfs_fs *fs, struct stream *s, const uint8_t *a) {
    uint32_t flags = get16(a + AT_FLAGS);
    if (!a[AT_NONRESIDENT]) {
        if (s->found) return false;
        s->size = s->valid = get32(a + AT_VALUE_LENGTH);
        s->resident = kmalloc(s->size ? s->size : 1);
        if (s->resident == NULL) return false;
        memcpy(s->resident, a + get16(a + AT_VALUE_OFFSET), s->size);
        s->encrypted = flags & AT_ENCRYPTED;
        s->found = true;
        return true;
    }
    uint64_t vcn = get64(a + AT_FIRST_VCN), end = get64(a + AT_LAST_VCN) + 1, lcn = 0;
    if (vcn == 0) {
        if (s->found) return false;
        s->size = get64(a + AT_SIZE);
        s->valid = get64(a + AT_VALID);
        s->encrypted = flags & AT_ENCRYPTED;
        if ((flags & AT_COMPRESSED) && a[AT_UNIT]) {
            if (a[AT_UNIT] > 8 || ((uint64_t)fs->cluster << a[AT_UNIT]) > 16 * MAX_CLUSTER) return false;
            s->unit = 1u << a[AT_UNIT];
        }
        s->found = true;
    } else if (!s->found || s->resident || s->count == 0 ||
               s->runs[s->count - 1].vcn + s->runs[s->count - 1].count != vcn) {
        return false;                                       /* a part is missing */
    }
    const uint8_t *p = a + get16(a + AT_RUNS_OFFSET), *stop = a + get32(a + AT_LENGTH);
    while (p < stop && *p != 0) {
        uint32_t count_bytes = *p & 15, lcn_bytes = *p >> 4;
        p++;
        if (count_bytes == 0 || count_bytes > 8 || lcn_bytes > 8 || count_bytes + lcn_bytes > (uint64_t)(stop - p)) return false;
        uint64_t count = 0, move = 0;
        for (uint32_t i = 0; i < count_bytes; i++) count |= (uint64_t)*p++ << (8 * i);
        for (uint32_t i = 0; i < lcn_bytes; i++) move |= (uint64_t)*p++ << (8 * i);
        if (lcn_bytes > 0 && lcn_bytes < 8 && (p[-1] & 0x80)) move |= ~0ull << (8 * lcn_bytes);     /* it is signed */
        lcn += move;
        if (count == 0 || count > UINT64_MAX / MAX_CLUSTER || vcn > UINT64_MAX / MAX_CLUSTER - count) return false;
        if (lcn_bytes > 0 && (lcn >= fs->clusters || count > fs->clusters - lcn)) return false;
        if (!add_run(s, vcn, count, lcn_bytes ? lcn : HOLE)) return false;
        vcn += count;
    }
    return vcn == end;
}

/* Find a stream of a file: in its record, or if that has a list of attributes,
   in the records which that names. `s` must be freed whatever comes back; true
   with s->found false: the file has none. */
static bool open_stream(const struct ntfs_fs *fs, uint64_t number, const uint8_t *record, uint32_t type,
                        const char *name, struct stream *s) {
    memset(s, 0, sizeof(*s));
    const uint8_t *list = find_attribute(fs, record, ATTR_LIST, "");
    if (list == NULL) {
        const uint8_t *a = find_attribute(fs, record, type, name);
        return a == NULL || add_part(fs, s, a);
    }
    struct stream all = { 0 };
    uint8_t *text = NULL;
    bool ok = add_part(fs, &all, list) && all.size <= 256 * 1024 && (text = kmalloc(all.size + 1)) != NULL &&
              stream_read(fs, &all, 0, text, all.size);
    for (uint64_t at = 0; ok && at + 26 <= all.size; ) {
        const uint8_t *e = text + at;
        uint32_t length = get16(e + 4), chars = e[6], text_at = e[7];
        if (length < 26 || length > all.size - at) break;
        at += length;
        bool same = get32(e) == type && chars == strlen(name) && text_at + 2 * chars <= length;
        for (uint32_t i = 0; same && i < chars; i++) same = get16(e + text_at + 2 * i) == (uint8_t)name[i];
        if (!same) continue;
        uint64_t holder = REF_RECORD(get64(e + 16)), first = get64(e + 8);
        uint8_t *other = holder == number ? NULL : load_record(fs, holder);
        const uint8_t *in = holder == number ? record : other, *a = NULL;
        ok = in != NULL && (holder == number || REF_RECORD(get64(in + REC_BASE)) == number);
        while (ok && (a = next_attribute(fs, in, a)) != NULL) {
            if (get32(a) == type && has_name(a, name) && (!a[AT_NONRESIDENT] || get64(a + AT_FIRST_VCN) == first)) break;
        }
        ok = ok && a != NULL && add_part(fs, s, a);
        kfree(other);
    }
    kfree(text);
    stream_free(&all);
    return ok;
}

/* ---- Nodes ------------------------------------------------------------------------------ */

/* Windows counts in tenths of a microsecond since 1601. */
static uint32_t unix_time(uint64_t t) {
    uint64_t seconds = t / 10000000;
    return seconds > 11644473600ull && seconds - 11644473600ull <= UINT32_MAX ? (uint32_t)(seconds - 11644473600ull) : 0;
}

static void fill_node(const struct ntfs_fs *fs, uint64_t ref, const char *name, size_t length, bool directory,
                      uint64_t size, uint32_t mtime, struct vfs_node *out) {
    /* Who may do what is kept in lists of its own. We show them all as readable,
       as FAT's, and nothing can be changed. */
    *out = (struct vfs_node){
        .is_directory = directory, .mode = directory ? 0x4000 | 0555 : 0x8000 | 0444, .links = 1,
        .size = directory ? 0 : size, .mtime = mtime, .id = ref, .ops = &ntfs_ops, .fs = (void *)fs,
    };
    memcpy(out->name, name, name_fits(name, length));
}

/* What a name's entry says about the size can be out of date (it is brought up
   to date when the file is closed): ask the file itself. */
static bool true_size(const struct ntfs_fs *fs, uint64_t number, uint64_t *size) {
    uint8_t *record = load_record(fs, number);
    if (record == NULL) return false;
    struct stream s;
    bool ok = open_stream(fs, number, record, ATTR_DATA, "", &s);
    *size = s.size;
    stream_free(&s);
    kfree(record);
    return ok;
}

/* ---- Directories --------------------------------------------------------------------------- */

typedef bool (*entry_fn)(const struct ntfs_fs *fs, uint64_t ref, const uint8_t *name, void *context);

/* The entries of one node, whose list begins at `list`. False: stop. */
static bool walk_node(const struct ntfs_fs *fs, const uint8_t *list, uint32_t room, entry_fn fn, void *context) {
    if (room < 16) return true;
    uint32_t at = get32(list), end = get32(list + 4);
    if (end > room) return true;
    while (at + ENTRY_NAME <= end) {
        const uint8_t *e = list + at;
        uint32_t length = get16(e + ENTRY_LENGTH), name_bytes = get16(e + ENTRY_NAME_BYTES);
        if (length < ENTRY_NAME || (length & 7) || length > end - at || (get16(e + ENTRY_FLAGS) & ENTRY_LAST)) break;
        const uint8_t *name = e + ENTRY_NAME;
        if (name_bytes >= NAME_TEXT && name_bytes <= length - ENTRY_NAME &&
            NAME_TEXT + 2u * name[NAME_LENGTH] <= name_bytes && name[NAME_KIND] != NAME_KIND_DOS &&
            REF_RECORD(get64(e)) >= FIRST_USER_RECORD) {
            if (!fn(fs, get64(e + ENTRY_REF), name, context)) return false;
        }
        at += length;
    }
    return true;
}

/* Every entry of a directory. The nodes of its tree come as they lie, not in
   order: we look for names by going through them all. */
static void walk(const struct ntfs_fs *fs, uint64_t number, entry_fn fn, void *context) {
    uint8_t *record = load_record(fs, number), *block = NULL;
    struct stream root = { 0 }, nodes = { 0 }, used = { 0 };
    if (record == NULL || !(get16(record + REC_FLAGS) & REC_DIRECTORY)) goto out;
    if (!open_stream(fs, number, record, ATTR_INDEX_ROOT, "$I30", &root) || !root.resident || root.size < 32) goto out;
    if (!walk_node(fs, root.resident + 16, (uint32_t)root.size - 16, fn, context)) goto out;
    uint32_t size = get32(root.resident + 8);
    if (size < SECTOR_SIZE || size > MAX_INDEX_BLOCK || (size & (size - 1))) goto out;
    if (!open_stream(fs, number, record, ATTR_INDEX, "$I30", &nodes) || !nodes.found) goto out;
    if (!open_stream(fs, number, record, ATTR_BITMAP, "$I30", &used) || !used.found) goto out;
    block = kmalloc(size);
    if (block == NULL) goto out;
    for (uint64_t i = 0; i < nodes.size / size && i / 8 < used.size; i++) {
        uint8_t bits;
        if (!stream_read(fs, &used, i / 8, &bits, 1)) break;
        if (!(bits & (1 << (i % 8)))) continue;
        if (!stream_read(fs, &nodes, i * size, block, size) || !fix_up(block, size, "INDX")) continue;
        if (!walk_node(fs, block + 24, size - 24, fn, context)) break;
    }
out:
    stream_free(&root);
    stream_free(&nodes);
    stream_free(&used);
    kfree(block);
    kfree(record);
}

/* Windows does not tell capitals from small letters. We do so for the plain
   ones only; the others must be right. */
static bool same_letters(const char *wanted, size_t wanted_length, const char *found, size_t found_length) {
    if (wanted_length != found_length && wanted_length != name_fits(found, found_length)) return false;
    for (size_t i = 0; i < wanted_length; i++) {
        char a = wanted[i], b = found[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return false;
    }
    return true;
}

struct lookup {
    const char *name;
    size_t length;
    struct vfs_node *out;
    char *text;                                             /* room for a name */
    bool found;
};

static bool match(const struct ntfs_fs *fs, uint64_t ref, const uint8_t *name, void *context) {
    struct lookup *l = context;
    size_t length = name_from_utf16(name + NAME_TEXT, name[NAME_LENGTH], l->text);
    if (!same_letters(l->name, l->length, l->text, length)) return true;
    bool exact = name_is(l->name, l->length, l->text, length);
    if (l->found && !exact) return true;                    /* Linux can have made both Name and name */
    fill_node(fs, ref, l->text, length, get32(name + NAME_FLAGS) & NAME_DIRECTORY, get64(name + NAME_SIZE),
              unix_time(get64(name + NAME_MODIFIED)), l->out);
    l->found = true;
    return !exact;
}

struct listing {
    vfs_visit visit;
    void *context;
    char *text;
};

static bool list_one(const struct ntfs_fs *fs, uint64_t ref, const uint8_t *name, void *context) {
    struct listing *l = context;
    struct vfs_node node;
    uint64_t size = get64(name + NAME_SIZE);
    size_t length = name_from_utf16(name + NAME_TEXT, name[NAME_LENGTH], l->text);
    bool directory = get32(name + NAME_FLAGS) & NAME_DIRECTORY;
    if (!directory) true_size(fs, REF_RECORD(ref), &size);
    fill_node(fs, ref, l->text, length, directory, size, unix_time(get64(name + NAME_MODIFIED)), &node);
    return l->visit(&node, l->context);
}

/* ---- The VFS operations ---------------------------------------------------------------------- */

static void ntfs_root(void *instance, struct vfs_node *out) {
    fill_node(instance, RECORD_ROOT, "/", 1, true, 0, 0, out);
}

static bool ntfs_lookup(const struct vfs_node *dir, const char *name, size_t length, struct vfs_node *out) {
    const struct ntfs_fs *fs = dir->fs;
    struct lookup l = { name, length, out, kmalloc(NAME_UTF8_MAX), false };
    if (l.text) walk(fs, REF_RECORD(dir->id), match, &l);
    kfree(l.text);
    if (l.found && !out->is_directory) l.found = true_size(fs, REF_RECORD(out->id), &out->size);
    return l.found;
}

static void ntfs_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    struct listing l = { visit, context, kmalloc(NAME_UTF8_MAX) };
    if (l.text) walk(dir->fs, REF_RECORD(dir->id), list_one, &l);
    kfree(l.text);
}

/* Is a file's content (`s`) what Windows would show? Not if it is a link, or kept
   elsewhere: what is here is then empty, or zeros. A file of OneDrive may be here
   as well as there; it is if no part of it is missing. */
static bool is_here(const struct ntfs_fs *fs, uint64_t number, const uint8_t *record, const struct stream *s) {
    const uint8_t *standard = value_of(find_attribute(fs, record, ATTR_STANDARD, ""), 36);
    if (standard && !(get32(standard + STD_FLAGS) & FLAG_REPARSE)) return true;
    struct stream link;
    uint8_t tag[4];
    bool ok = open_stream(fs, number, record, ATTR_REPARSE, "", &link);
    bool here = ok && !link.found;
    if (ok && link.found && stream_read(fs, &link, 0, tag, 4) && REPARSE_CLOUD(get32(tag))) {
        here = true;
        for (uint32_t i = 0; i < s->count; i++) if (s->runs[i].lcn == HOLE) here = false;
    }
    stream_free(&link);
    return here;
}

static int64_t ntfs_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    const struct ntfs_fs *fs = file->fs;
    uint64_t number = REF_RECORD(file->id);
    uint8_t *record = load_record(fs, number);
    if (record == NULL) return -1;
    struct stream s = { 0 };
    int64_t result = -1;
    if (open_stream(fs, number, record, ATTR_DATA, "", &s) && is_here(fs, number, record, &s)) {
        if (offset >= s.size) length = 0;
        else if (length > s.size - offset) length = s.size - offset;
        if (length == 0 || stream_read(fs, &s, offset, buffer, length)) result = (int64_t)length;
    }
    stream_free(&s);
    kfree(record);
    return result;
}

static void ntfs_unmount(void *instance) {
    struct ntfs_fs *fs = instance;
    stream_free(&fs->mft);
    kfree(fs);
}

static bool ntfs_usage(void *instance, struct vfs_usage *out) {
    const struct ntfs_fs *fs = instance;
    out->block_size = fs->cluster;
    out->blocks = fs->clusters;
    out->free = fs->free_clusters;
    out->read_only = true;
    return true;
}

const struct vfs_ops ntfs_ops = {
    .type = "ntfs", .root = ntfs_root, .lookup = ntfs_lookup, .list = ntfs_list, .read = ntfs_read,
    .unmount = ntfs_unmount, .usage = ntfs_usage, .shared_reads = true,
};

/* ---- Mounting ----------------------------------------------------------------------------------- */

/* The size of records and index blocks: a number of clusters, or if it is
   negative, a power of two in bytes. 0 if it makes no sense. */
static uint32_t unit_size(uint8_t value, uint32_t cluster, uint32_t most) {
    uint64_t size = value < 0x80 ? (uint64_t)value * cluster : 256 - value < 32 ? 1ull << (256 - value) : 0;
    return size >= SECTOR_SIZE && size <= most && (size & (size - 1)) == 0 ? (uint32_t)size : 0;
}

/* Count the free clusters, once: nothing changes. */
static void count_free(struct ntfs_fs *fs) {
    uint8_t *record = load_record(fs, RECORD_BITMAP), *data = kmalloc(4096);
    struct stream s = { 0 };
    if (record && data && open_stream(fs, RECORD_BITMAP, record, ATTR_DATA, "", &s) && s.found) {
        uint64_t bytes = (fs->clusters + 7) / 8;
        for (uint64_t at = 0; at < bytes && at < s.size; at += 4096) {
            uint64_t n = 4096;
            if (n > bytes - at) n = bytes - at;
            if (n > s.size - at) n = s.size - at;
            if (!stream_read(fs, &s, at, data, n)) break;
            for (uint64_t i = 0; i < n; i++) {
                uint64_t left = fs->clusters - (at + i) * 8;
                uint8_t taken = data[i] | (left < 8 ? (uint8_t)(0xFF << left) : 0);
                fs->free_clusters += 8 - (uint64_t)__builtin_popcount(taken);
            }
        }
    }
    stream_free(&s);
    kfree(data);
    kfree(record);
}

static const char *open_mft(struct ntfs_fs *fs, uint64_t lcn) {
    /* The MFT's own record says where the rest of the MFT is. */
    uint8_t *record = kmalloc(fs->record);
    const char *problem = NULL;
    if (record == NULL) return "no memory";
    if (lcn >= fs->clusters || !read_bytes(fs, lcn * fs->cluster, record, fs->record) ||
        !fix_up(record, fs->record, "FILE")) {
        problem = "its file table is damaged";
    } else {
        /* If that is in many parts, the list of them is in the first one. */
        const uint8_t *a = find_attribute(fs, record, ATTR_DATA, "");
        struct stream whole;
        if (a == NULL || !add_part(fs, &fs->mft, a) || fs->mft.resident) {
            problem = "its file table is damaged";
        } else if (find_attribute(fs, record, ATTR_LIST, "")) {
            if (open_stream(fs, RECORD_MFT, record, ATTR_DATA, "", &whole) && whole.found) {
                stream_free(&fs->mft);
                fs->mft = whole;
            } else {
                stream_free(&whole);
                problem = "its file table is damaged";
            }
        }
    }
    kfree(record);
    return problem;
}

void *ntfs_open(struct blockdev *disk) {
    uint8_t boot[SECTOR_SIZE];
    if (!blockdev_read(disk, 0, 1, boot) || memcmp(boot + 3, "NTFS    ", 8) != 0) return NULL;
    struct ntfs_fs *fs = kmalloc(sizeof(*fs));
    if (fs == NULL) return NULL;
    memset(fs, 0, sizeof(*fs));
    fs->disk = disk;
    const char *problem = "its boot sector is damaged";
    uint32_t sector = get16(boot + 11), per_cluster = boot[13];
    /* Clusters above 64 KiB have a negative power of two there, too. */
    if (per_cluster > 0x80) per_cluster = 256 - per_cluster < 16 ? 1u << (256 - per_cluster) : 0;
    uint64_t sectors = get64(boot + 40);
    if (sector < SECTOR_SIZE || sector > 4096 || (sector & (sector - 1)) || per_cluster == 0 ||
        (per_cluster & (per_cluster - 1))) goto fail;
    if ((uint64_t)sector * per_cluster > MAX_CLUSTER) {
        problem = "its clusters are bigger than 64 KiB";
        goto fail;
    }
    fs->cluster = sector * per_cluster;
    fs->record = unit_size(boot[64], fs->cluster, MAX_RECORD);
    fs->index_block = unit_size(boot[68], fs->cluster, MAX_INDEX_BLOCK);
    if (sectors == 0 || sectors > disk->sectors / (sector / SECTOR_SIZE) || fs->record == 0 || fs->index_block == 0) goto fail;
    fs->clusters = sectors / per_cluster;
    problem = open_mft(fs, get64(boot + 48));
    if (problem) goto fail;
    uint8_t *root = load_record(fs, RECORD_ROOT);
    problem = "it has no root directory";
    if (root == NULL) goto fail;
    kfree(root);
    count_free(fs);

    /* Shut down with "fast startup", Windows keeps changes that are not on the
       disk yet. They are not lost, and we do not touch them; but we do not see them. */
    uint8_t *volume = load_record(fs, RECORD_VOLUME);
    const uint8_t *info = volume ? value_of(find_attribute(fs, volume, ATTR_VOLUME, ""), 12) : NULL;
    if (info && (get16(info + 10) & 1)) {
        kprintf("ntfs: %s was not cleanly unmounted: its last changes may be missing\n", disk->name);
    }
    kfree(volume);
    return fs;

fail:
    kprintf("ntfs: %s: %s\n", disk->name, problem);
    ntfs_unmount(fs);
    return NULL;
}
