/* tar: pack files and directories into one archive file, list what is in
   one, and unpack it again. The archive uses the ustar format, which the
   tar on Linux and macOS read and write too. */
#include <stdint.h>
#include "shell.h"
#include "print.h"
#include "string.h"
#include "vfs.h"
#include "heap.h"
#include "path.h"
#include "rtc.h"

#define BLOCK 512                   /* a tar file is made of 512-byte blocks */

/* One header block. Every number is written in octal, as ASCII text. */
struct __attribute__((packed)) tar_header {
    char name[100];                 /* the path, inside the archive        */
    char mode[8];                   /* permissions, such as "0000644"      */
    char uid[8], gid[8];            /* owner and group numbers             */
    char size[12];                  /* bytes of data after this header     */
    char mtime[12];                 /* last changed, in Unix time          */
    char checksum[8];               /* sum of the header's bytes           */
    char type;                      /* '0' file, '5' directory, '2' symlink */
    char linkname[100];             /* where a symlink points              */
    char magic[6];                  /* "ustar" and a '\0'                  */
    char version[2];                /* "00"                                */
    char uname[32], gname[32];      /* owner and group names               */
    char devmajor[8], devminor[8];  /* for device files: not used here     */
    char prefix[155];               /* a longer path: prefix + "/" + name  */
    char padding[12];
};
_Static_assert(sizeof(struct tar_header) == BLOCK, "a tar header is one block");

/* ---- Numbers in octal ----------------------------------------------------- */

/* Write `value` as `width - 1` octal digits and a '\0', zeros in front. */
static void put_octal(char *field, size_t width, uint64_t value) {
    field[width - 1] = '\0';
    for (size_t i = width - 1; i > 0; i--) {
        field[i - 1] = '0' + (value & 7);
        value >>= 3;
    }
}

/* Read an octal field. Spaces and '\0' end it. */
static uint64_t get_octal(const char *field, size_t width) {
    uint64_t value = 0;
    size_t i = 0;
    while (i < width && field[i] == ' ') i++;
    for (; i < width && field[i] >= '0' && field[i] <= '7'; i++) value = value * 8 + (field[i] - '0');
    return value;
}

/* The checksum adds up all 512 bytes, counting the checksum field itself
   as 8 spaces (it cannot contain its own sum). */
static uint32_t header_sum(const struct tar_header *h) {
    const uint8_t *bytes = (const uint8_t *)h;
    uint32_t sum = 0;
    for (size_t i = 0; i < BLOCK; i++) {
        bool in_checksum = i >= 148 && i < 156;
        sum += in_checksum ? ' ' : bytes[i];
    }
    return sum;
}

/* ---- Making an archive ------------------------------------------------------ */

/* The archive is built in memory, then saved in one go. */
struct archive {
    uint8_t *data;
    size_t length, capacity;
    bool verbose;
    bool failed;
};

static uint8_t *grow(struct archive *a, size_t bytes) {
    if (a->length + bytes > a->capacity) {
        size_t capacity = a->capacity ? a->capacity * 2 : 16 * BLOCK;
        while (capacity < a->length + bytes) capacity *= 2;
        uint8_t *bigger = kmalloc(capacity);
        if (bigger == NULL) {
            a->failed = true;
            return NULL;
        }
        if (a->length) memcpy(bigger, a->data, a->length);
        kfree(a->data);
        a->data = bigger;
        a->capacity = capacity;
    }
    uint8_t *place = a->data + a->length;
    memset(place, 0, bytes);                 /* tar pads with zeros */
    a->length += bytes;
    return place;
}

/* Put `name` in the header: in `name` if it fits, or else split at a '/'
   between `prefix` (155) and `name` (100). False if it cannot fit. */
static bool set_name(struct tar_header *h, const char *name) {
    size_t length = strlen(name);
    if (length <= sizeof(h->name)) {
        memcpy(h->name, name, length);       /* exactly 100 needs no '\0' */
        return true;
    }
    for (size_t slash = length; slash-- > 0; ) {
        if (name[slash] != '/') continue;
        if (slash <= sizeof(h->prefix) && length - slash - 1 <= sizeof(h->name)) {
            memcpy(h->prefix, name, slash);
            memcpy(h->name, name + slash + 1, length - slash - 1);
            return true;
        }
    }
    return false;
}

/* Add one header for `node`, stored as `name`. */
static struct tar_header *add_header(struct archive *a, const char *name,
                                     const struct vfs_node *node, char type, uint64_t size) {
    struct tar_header h;
    memset(&h, 0, sizeof(h));
    if (!set_name(&h, name)) {
        shell_error("tar: name too long, left out: %s\n", name);
        return NULL;
    }
    put_octal(h.mode, sizeof(h.mode), node->mode & 07777);
    put_octal(h.uid, sizeof(h.uid), 0);
    put_octal(h.gid, sizeof(h.gid), 0);
    put_octal(h.size, sizeof(h.size), size);
    put_octal(h.mtime, sizeof(h.mtime), node->mtime);
    h.type = type;
    memcpy(h.magic, "ustar", 6);
    memcpy(h.version, "00", 2);
    memcpy(h.uname, "root", 5);
    memcpy(h.gname, "root", 5);
    /* The sum is written as 6 octal digits, a '\0' and a space. */
    put_octal(h.checksum, 7, header_sum(&h));
    h.checksum[7] = ' ';

    struct tar_header *place = (struct tar_header *)grow(a, BLOCK);
    if (place == NULL) return NULL;
    *place = h;
    if (a->verbose) kprintf("%s\n", name);
    return place;
}

/* The names in a directory, gathered first: vfs_list holds the file system
   lock while it runs, so its callback must not read files itself. */
struct names {
    char (*list)[VFS_NAME_MAX];
    int count, capacity;
};

static bool add_name(const struct vfs_node *entry, void *context) {
    struct names *n = context;
    if (n->count == n->capacity) {
        int capacity = n->capacity ? n->capacity * 2 : 16;
        char (*bigger)[VFS_NAME_MAX] = kmalloc(capacity * VFS_NAME_MAX);
        if (bigger == NULL) return false;
        if (n->count) memcpy(bigger, n->list, n->count * VFS_NAME_MAX);
        kfree(n->list);
        n->list = bigger;
        n->capacity = capacity;
    }
    memcpy(n->list[n->count++], entry->name, VFS_NAME_MAX);
    return true;
}

/* Add the file, link or directory at `path` (full path) as `name`. */
static void add_path(struct archive *a, const char *path, const char *name,
                     const char *archive_path, int depth) {
    struct vfs_node node;
    /* Links are stored as links, not as what they point to. */
    if (depth > 16 || !vfs_find_link(path, &node)) {
        shell_error("tar: cannot find %s\n", name);
        return;
    }
    if (strcmp(path, archive_path) == 0) return;   /* never pack the archive into itself */

    if (vfs_is_link(&node)) {
        char target[PATH_MAX];
        if (vfs_readlink(path, target, sizeof(target)) < 0 || strlen(target) > 100) {
            shell_error("tar: cannot store the link %s\n", name);
            return;
        }
        struct tar_header *h = add_header(a, name, &node, '2', 0);
        if (h == NULL) return;
        memcpy(h->linkname, target, strlen(target));
        put_octal(h->checksum, 7, header_sum(h));      /* linkname changed the sum */
        h->checksum[7] = ' ';
    } else if (node.is_directory) {
        char dir_name[PATH_MAX + 1];                    /* directories end in '/' */
        size_t n = strlen(name);
        memcpy(dir_name, name, n);
        if (n == 0 || name[n - 1] != '/') dir_name[n++] = '/';
        dir_name[n] = '\0';
        if (add_header(a, dir_name, &node, '5', 0) == NULL) return;

        struct names names = { NULL, 0, 0 };
        vfs_list(path, add_name, &names);
        for (int i = 0; i < names.count; i++) {
            char child[PATH_MAX], child_name[PATH_MAX];
            size_t m = strlen(names.list[i]);
            if (!path_resolve(path, names.list[i], child) || n + m >= PATH_MAX) continue;
            memcpy(child_name, dir_name, n);
            memcpy(child_name + n, names.list[i], m + 1);
            add_path(a, child, child_name, archive_path, depth + 1);
        }
        kfree(names.list);
    } else {
        uint8_t *data = vfs_read_file(&node);
        if (data == NULL) {
            shell_error("tar: cannot read %s\n", name);
            return;
        }
        if (add_header(a, name, &node, '0', node.size) != NULL) {
            /* The data, padded with zeros to a whole number of blocks. */
            size_t blocks = (node.size + BLOCK - 1) / BLOCK;
            uint8_t *place = grow(a, blocks * BLOCK);
            if (place) memcpy(place, data, node.size);
        }
        kfree(data);
    }
}

static void create(const char *archive_name, int count, char **paths, bool verbose) {
    char archive_path[PATH_MAX];
    if (!shell_path(archive_name, archive_path)) return;
    struct archive a = { NULL, 0, 0, verbose, false };
    for (int i = 0; i < count; i++) {
        char path[PATH_MAX];
        if (!shell_path(paths[i], path)) continue;
        /* Store "docs/a.txt", not "/home/docs/a.txt": like GNU tar, drop a
           leading '/', so unpacking never writes outside where you are. */
        const char *name = paths[i];
        while (*name == '/') name++;
        if (*name == '\0') name = ".";
        add_path(&a, path, name, archive_path, 0);
    }
    grow(&a, 2 * BLOCK);                     /* the end: two blocks of zeros */
    if (a.failed) shell_error("tar: out of memory\n");
    else shell_write_file(archive_name, (const char *)a.data, a.length, false);
    kfree(a.data);
}

/* ---- Reading an archive ----------------------------------------------------- */

/* The full name of an entry: prefix + "/" + name, each possibly without '\0'. */
static void entry_name(const struct tar_header *h, char *out, size_t size) {
    size_t used = 0;
    for (size_t i = 0; i < sizeof(h->prefix) && h->prefix[i] && used + 2 < size; i++) out[used++] = h->prefix[i];
    if (used > 0) out[used++] = '/';
    for (size_t i = 0; i < sizeof(h->name) && h->name[i] && used + 1 < size; i++) out[used++] = h->name[i];
    out[used] = '\0';
}

/* A name that is safe to unpack: not absolute and no ".." in it, so an
   archive cannot write to /bin or to a directory above this one. */
static bool safe_name(const char *name) {
    if (name[0] == '/' || name[0] == '\0') return false;
    for (const char *p = name; *p; ) {
        size_t n = 0;
        while (p[n] && p[n] != '/') n++;
        if (n == 2 && p[0] == '.' && p[1] == '.') return false;
        p += n;
        while (*p == '/') p++;
    }
    return true;
}

static void mode_text(char type, uint32_t mode, char *out) {
    out[0] = type == '5' ? 'd' : type == '2' ? 'l' : '-';
    const char *letters = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) out[1 + i] = (mode & (0400 >> i)) ? letters[i] : '-';
    out[10] = '\0';
}

/* Make each directory on the way to `path` ("a/b/c.txt" makes a and a/b). */
static void make_parents(const char *path) {
    char partial[PATH_MAX];
    for (size_t i = 1; path[i]; i++) {
        if (path[i] != '/') continue;
        memcpy(partial, path, i);
        partial[i] = '\0';
        struct vfs_node node;
        if (!vfs_find(partial, &node)) vfs_create(partial, true, &node);
    }
}

/* Does any directory on the way to `path` (a full path) lie under `base`
   and turn out to be a symbolic link? An archive could make "x -> /bin"
   and then hold "x/cat": writing that would go through the link and
   replace /bin/cat. So, like bsdtar, we never unpack through a link. */
static bool through_link(const char *base, const char *path) {
    char partial[PATH_MAX];
    size_t start = strlen(base);                 /* only check below where we unpack */
    if (start == 1) start = 0;                   /* base "/": check from the start */
    for (size_t i = start + 1; path[i]; i++) {
        if (path[i] != '/') continue;
        memcpy(partial, path, i);
        partial[i] = '\0';
        struct vfs_node node;
        if (vfs_find_link(partial, &node) && vfs_is_link(&node)) return true;
    }
    return false;
}

static void extract_entry(char type, const char *name, const char *target,
                          const uint8_t *data, uint64_t size) {
    char base[PATH_MAX], path[PATH_MAX];
    if (!shell_path(".", base) || !shell_path(name, path)) return;
    if (through_link(base, path)) {
        shell_error("tar: skipping %s (it would be written through a symbolic link)\n", name);
        return;
    }
    make_parents(path);
    struct vfs_node node;
    bool exists = vfs_find_link(path, &node);
    /* An old link with this name is replaced, never followed. */
    if (exists && vfs_is_link(&node)) {
        vfs_remove(path);
        exists = false;
    }
    if (type == '5') {
        if (!exists && !vfs_create(path, true, &node)) {
            shell_error("tar: could not make %s\n", name);
        }
    } else if (type == '2') {
        if (exists) vfs_remove(path);
        if (!vfs_symlink(target, path)) shell_error("tar: could not make the link %s\n", name);
    } else if (type == '0' || type == '\0') {
        shell_write_file(name, (const char *)data, size, false);
    } else {
        shell_error("tar: skipping %s (type %c is not supported)\n", name, type);
    }
}

/* Go through the archive: list it (-t) or unpack it (-x). */
static void read_archive(const char *archive_name, bool extract, bool verbose) {
    char path[PATH_MAX];
    struct vfs_node file;
    if (!shell_path(archive_name, path)) return;
    if (!vfs_find(path, &file) || file.is_directory) {
        shell_error("tar: no such file: %s\n", archive_name);
        return;
    }
    uint8_t *data = vfs_read_file(&file);
    if (data == NULL) {
        shell_error("tar: could not read %s\n", archive_name);
        return;
    }
    /* An archive is whole blocks, and at least the two zero blocks. */
    if (file.size < 2 * BLOCK || file.size % BLOCK != 0) {
        shell_error("tar: %s is not a tar archive\n", archive_name);
        kfree(data);
        return;
    }
    static char long_name[PATH_MAX], long_link[PATH_MAX];
    long_name[0] = long_link[0] = '\0';
    bool skip_next = false;
    uint64_t offset = 0;
    while (offset + BLOCK <= file.size) {
        const struct tar_header *h = (const struct tar_header *)(data + offset);
        if (h->name[0] == '\0') break;                   /* the zero blocks at the end */
        if (memcmp(h->magic, "ustar", 5) != 0 ||
            get_octal(h->checksum, sizeof(h->checksum)) != header_sum(h)) {
            shell_error("tar: %s is not a tar archive, or is damaged\n", archive_name);
            break;
        }
        uint64_t size = get_octal(h->size, sizeof(h->size));
        uint64_t data_blocks = (size + BLOCK - 1) / BLOCK;
        if (offset + BLOCK + data_blocks * BLOCK > file.size) {
            shell_error("tar: %s ends too soon\n", archive_name);
            break;
        }
        const uint8_t *entry_data = data + offset + BLOCK;
        offset += BLOCK + data_blocks * BLOCK;

        /* GNU tar's own format: a name or link target longer than 100
           bytes comes first, as the data of an entry of type 'L' (name)
           or 'K' (link target) called "././@LongLink". It belongs to the
           entry that follows. */
        if (h->type == 'L' || h->type == 'K') {
            char *into = h->type == 'L' ? long_name : long_link;
            if (size == 0 || size > PATH_MAX) {
                shell_error("tar: a name in %s is too long for this kernel\n", archive_name);
                into[0] = '\0';
                skip_next = true;
                continue;
            }
            memcpy(into, entry_data, size);
            into[size - 1] = '\0';                  /* the data ends with '\0' */
            continue;
        }
        if (skip_next) {                             /* its long name did not fit */
            skip_next = false;
            long_name[0] = long_link[0] = '\0';
            continue;
        }
        char name[PATH_MAX], target[PATH_MAX];
        if (long_name[0]) memcpy(name, long_name, sizeof(name));
        else entry_name(h, name, sizeof(name));
        if (long_link[0]) {
            memcpy(target, long_link, sizeof(target));
        } else {
            memcpy(target, h->linkname, 100);        /* may fill all 100 bytes */
            target[100] = '\0';
        }
        long_name[0] = long_link[0] = '\0';

        if (!extract || verbose) {
            if (!extract && verbose) {           /* tar -tvf: like ls -l */
                char mode[11];
                mode_text(h->type, get_octal(h->mode, sizeof(h->mode)), mode);
                struct date_time t;
                unix_to_date(get_octal(h->mtime, sizeof(h->mtime)), &t);
                kprintf("%s %8lu %d-%02d-%02d %02d:%02d %s", mode, size,
                        t.year, t.month, t.day, t.hour, t.minute, name);
                if (h->type == '2') kprintf(" -> %s", target);
                kprintf("\n");
            } else {
                kprintf("%s\n", name);
            }
        }
        if (extract) {
            if (safe_name(name)) extract_entry(h->type, name, target, entry_data, size);
            else shell_error("tar: skipping %s (outside this directory)\n", name);
        }
    }
    kfree(data);
}

/* ---- The command ------------------------------------------------------------- */

/* tar -cf ARCHIVE PATH...   make an archive
   tar -tf ARCHIVE           list it
   tar -xf ARCHIVE           unpack it here
   Add v (-cvf, -tvf, -xvf) to see each name. The '-' may be left out. */
static void cmd_tar(int argc, char **argv) {
    if (argc < 3) {
        shell_usage(argv[0]);
        return;
    }
    char mode = 0;
    bool verbose = false, file_flag = false;
    for (const char *f = argv[1][0] == '-' ? argv[1] + 1 : argv[1]; *f; f++) {
        if (*f == 'c' || *f == 't' || *f == 'x') {
            if (mode && mode != *f) {
                shell_error("tar: use only one of c, t and x\n");
                return;
            }
            mode = *f;
        } else if (*f == 'v') {
            verbose = true;
        } else if (*f == 'f') {
            file_flag = true;
        } else {
            shell_error("tar: unknown option %c\n", *f);
            shell_usage(argv[0]);
            return;
        }
    }
    if (mode == 0 || !file_flag) {
        shell_error("tar: say c (create), t (list) or x (extract), and f ARCHIVE\n");
        return;
    }
    if (mode == 'c') {
        if (argc < 4) {
            shell_error("tar: name what to put in the archive\n");
            return;
        }
        create(argv[2], argc - 3, argv + 3, verbose);
    } else {
        read_archive(argv[2], mode == 'x', verbose);
    }
}

const struct command tar_commands[] = {
    { "tar", "tar -cf|-tf|-xf ARCHIVE [PATH...]",
      "pack files into one archive (c), list it (t) or unpack it (x); v shows names",
      NEEDS_FILES, cmd_tar },
    { NULL, NULL, NULL, NEEDS_FILES, NULL },
};
