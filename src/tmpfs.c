#include "tmpfs.h"
#include "heap.h"
#include "rtc.h"
#include "string.h"

/* Every file and directory is a struct tmp_node. A vfs_node names one by
   its id (never reused), not by its address: a vfs_node copy may outlive
   the file (an open file whose name was deleted), and then the lookup by
   id fails cleanly instead of touching freed memory. */

#define BUCKETS 64

struct tmp_node {
    uint64_t id;
    char name[VFS_NAME_MAX];
    uint16_t mode;
    uint32_t uid, gid;
    uint32_t mtime;
    uint8_t *data;                  /* a file's bytes, or a link's target */
    uint64_t size, capacity;
    struct tmp_node *parent;
    struct tmp_node *children;      /* a directory's entries */
    struct tmp_node *sibling;       /* the next entry in the same directory */
    struct tmp_node *hash_next;     /* the next in its bucket of the id table */
};

struct tmpfs {
    struct tmp_node *buckets[BUCKETS];
    struct tmp_node *root;
    uint64_t next_id;
    uint64_t used, limit;           /* bytes held by files */
};

static bool is_dir(const struct tmp_node *n) {
    return (n->mode & VFS_MODE_TYPE) == VFS_MODE_DIRECTORY;
}

static struct tmp_node *by_id(struct tmpfs *fs, uint64_t id) {
    for (struct tmp_node *n = fs->buckets[id % BUCKETS]; n; n = n->hash_next) {
        if (n->id == id) return n;
    }
    return NULL;
}

static void fill(struct tmpfs *fs, const struct tmp_node *n, struct vfs_node *out) {
    memset(out, 0, sizeof(*out));
    memcpy(out->name, n->name, VFS_NAME_MAX);
    out->is_directory = is_dir(n);
    out->size = is_dir(n) ? 0 : n->size;
    out->mode = n->mode;
    out->uid = n->uid;
    out->gid = n->gid;
    out->links = is_dir(n) ? 2 : 1;
    out->mtime = n->mtime;
    out->id = n->id;
    out->ops = &tmpfs_ops;
    out->fs = fs;
}

static struct tmp_node *new_node(struct tmpfs *fs, struct tmp_node *parent, const char *name,
                                 size_t length, uint16_t mode) {
    struct tmp_node *n = kmalloc(sizeof(*n));
    if (n == NULL) return NULL;
    memset(n, 0, sizeof(*n));
    n->id = fs->next_id++;
    if (length >= VFS_NAME_MAX) length = VFS_NAME_MAX - 1;
    memcpy(n->name, name, length);
    n->mode = mode;
    n->mtime = rtc_now();
    n->parent = parent;
    n->hash_next = fs->buckets[n->id % BUCKETS];
    fs->buckets[n->id % BUCKETS] = n;
    if (parent) {
        n->sibling = parent->children;
        parent->children = n;
        parent->mtime = n->mtime;
    }
    return n;
}

/* Take n out of its directory and the id table, and free it. */
static void free_node(struct tmpfs *fs, struct tmp_node *n) {
    if (n->parent) {
        for (struct tmp_node **link = &n->parent->children; *link; link = &(*link)->sibling) {
            if (*link == n) {
                *link = n->sibling;
                break;
            }
        }
    }
    for (struct tmp_node **link = &fs->buckets[n->id % BUCKETS]; *link; link = &(*link)->hash_next) {
        if (*link == n) {
            *link = n->hash_next;
            break;
        }
    }
    fs->used -= n->capacity;
    kfree(n->data);
    kfree(n);
}

void *tmpfs_new(uint64_t limit) {
    struct tmpfs *fs = kmalloc(sizeof(*fs));
    if (fs == NULL) return NULL;
    memset(fs, 0, sizeof(*fs));
    fs->next_id = 1;
    fs->limit = limit;
    fs->root = new_node(fs, NULL, "/", 1, VFS_MODE_DIRECTORY | 01777);   /* like /tmp: sticky */
    if (fs->root == NULL) {
        kfree(fs);
        return NULL;
    }
    return fs;
}

static struct tmp_node *child(struct tmp_node *dir, const char *name, size_t length) {
    for (struct tmp_node *n = dir->children; n; n = n->sibling) {
        if (strlen(n->name) == length && memcmp(n->name, name, length) == 0) return n;
    }
    return NULL;
}

static void tmpfs_root(void *instance, struct vfs_node *out) {
    struct tmpfs *fs = instance;
    fill(fs, fs->root, out);
}

static bool tmpfs_lookup(const struct vfs_node *dir, const char *name, size_t length,
                         struct vfs_node *out) {
    struct tmpfs *fs = dir->fs;
    struct tmp_node *d = by_id(fs, dir->id), *n;
    if (d == NULL || !is_dir(d) || (n = child(d, name, length)) == NULL) return false;
    fill(fs, n, out);
    return true;
}

static void tmpfs_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    struct tmpfs *fs = dir->fs;
    struct tmp_node *d = by_id(fs, dir->id);
    if (d == NULL || !is_dir(d)) return;
    for (struct tmp_node *n = d->children; n; n = n->sibling) {
        struct vfs_node node;
        fill(fs, n, &node);
        if (!visit(&node, context)) return;
    }
}

static int64_t tmpfs_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    struct tmpfs *fs = file->fs;
    struct tmp_node *n = by_id(fs, file->id);
    if (n == NULL || is_dir(n)) return -1;
    if (offset >= n->size) return 0;
    if (length > n->size - offset) length = n->size - offset;
    memcpy(buffer, n->data + offset, length);
    return (int64_t)length;
}

static bool tmpfs_create(const struct vfs_node *dir, const char *name, size_t length,
                         bool directory, struct vfs_node *out) {
    struct tmpfs *fs = dir->fs;
    struct tmp_node *d = by_id(fs, dir->id);
    if (d == NULL || !is_dir(d) || length == 0 || length >= VFS_NAME_MAX) return false;
    struct tmp_node *n = new_node(fs, d, name, length,
                                  directory ? VFS_MODE_DIRECTORY | 0755 : VFS_MODE_FILE | 0644);
    if (n == NULL) return false;
    fill(fs, n, out);
    return true;
}

/* Make room for `size` bytes, growing by doubling. */
static bool reserve(struct tmpfs *fs, struct tmp_node *n, uint64_t size) {
    if (size <= n->capacity) return true;
    if (size > fs->limit) return false;                 /* before doubling: that must end */
    uint64_t capacity = n->capacity ? n->capacity : 64;
    while (capacity < size) capacity *= 2;
    if (fs->used - n->capacity + capacity > fs->limit) {
        capacity = size;                                /* only what is needed */
        if (fs->used - n->capacity + capacity > fs->limit) return false;   /* full */
    }
    uint8_t *bigger = kmalloc(capacity);
    if (bigger == NULL) return false;
    if (n->size) memcpy(bigger, n->data, n->size);
    kfree(n->data);
    fs->used = fs->used - n->capacity + capacity;
    n->data = bigger;
    n->capacity = capacity;
    return true;
}

static int64_t tmpfs_write(struct vfs_node *file, uint64_t offset, const void *buffer, uint64_t length) {
    struct tmpfs *fs = file->fs;
    struct tmp_node *n = by_id(fs, file->id);
    if (n == NULL || is_dir(n)) return -1;
    if (length == 0) return 0;                          /* an empty file has no data to point into */
    if (offset == VFS_APPEND) offset = n->size;
    if (offset + length < offset) return -1;
    if (!reserve(fs, n, offset + length)) return -1;
    if (offset > n->size) memset(n->data + n->size, 0, offset - n->size);   /* a gap reads as 0 */
    memcpy(n->data + offset, buffer, length);
    if (offset + length > n->size) n->size = offset + length;
    n->mtime = rtc_now();
    file->size = n->size;
    file->mtime = n->mtime;
    return (int64_t)length;
}

static bool tmpfs_truncate(struct vfs_node *file) {
    struct tmpfs *fs = file->fs;
    struct tmp_node *n = by_id(fs, file->id);
    if (n == NULL || is_dir(n)) return false;
    fs->used -= n->capacity;
    kfree(n->data);
    n->data = NULL;
    n->size = n->capacity = 0;
    n->mtime = rtc_now();
    file->size = 0;
    return true;
}

static bool tmpfs_remove(const struct vfs_node *dir, const char *name, size_t length) {
    struct tmpfs *fs = dir->fs;
    struct tmp_node *d = by_id(fs, dir->id), *n;
    if (d == NULL || (n = child(d, name, length)) == NULL) return false;
    if (n->children) return false;                     /* only empty directories */
    d->mtime = rtc_now();
    free_node(fs, n);
    return true;
}

static bool tmpfs_rename(const struct vfs_node *from, const char *name, size_t length,
                         const struct vfs_node *to, const char *new_name, size_t new_length) {
    struct tmpfs *fs = from->fs;
    struct tmp_node *a = by_id(fs, from->id), *b = by_id(fs, to->id), *n;
    if (a == NULL || b == NULL || !is_dir(b) || new_length == 0 || new_length >= VFS_NAME_MAX ||
        (n = child(a, name, length)) == NULL) return false;
    /* A directory may not move into itself or below it. */
    for (struct tmp_node *p = b; p; p = p->parent) if (p == n) return false;
    for (struct tmp_node **link = &a->children; *link; link = &(*link)->sibling) {
        if (*link == n) {
            *link = n->sibling;
            break;
        }
    }
    memset(n->name, 0, sizeof(n->name));
    memcpy(n->name, new_name, new_length);
    n->parent = b;
    n->sibling = b->children;
    b->children = n;
    a->mtime = b->mtime = rtc_now();
    return true;
}

static bool tmpfs_symlink(const struct vfs_node *dir, const char *name, size_t length,
                          const char *target, struct vfs_node *out) {
    struct tmpfs *fs = dir->fs;
    struct tmp_node *d = by_id(fs, dir->id);
    if (d == NULL || length == 0 || length >= VFS_NAME_MAX) return false;
    struct tmp_node *n = new_node(fs, d, name, length, VFS_MODE_LINK | 0777);
    size_t target_length = strlen(target);
    if (n == NULL) return false;
    if (!reserve(fs, n, target_length)) {
        free_node(fs, n);
        return false;
    }
    memcpy(n->data, target, target_length);
    n->size = target_length;
    fill(fs, n, out);
    return true;
}

/* Free a whole tree, children first. */
static void free_tree(struct tmpfs *fs, struct tmp_node *n) {
    while (n->children) free_tree(fs, n->children);
    free_node(fs, n);
}

static void tmpfs_unmount(void *instance) {
    struct tmpfs *fs = instance;
    free_tree(fs, fs->root);
    kfree(fs);
}

static bool tmpfs_setattr(struct vfs_node *node, uint16_t mode, uint32_t uid, uint32_t gid) {
    struct tmp_node *n = by_id(node->fs, node->id);
    if (n == NULL) return false;
    n->mode = (uint16_t)((n->mode & VFS_MODE_TYPE) | (mode & 07777));
    n->uid = uid;
    n->gid = gid;
    node->mode = n->mode;
    node->uid = uid;
    node->gid = gid;
    return true;
}

static bool tmpfs_usage(void *instance, struct vfs_usage *out) {
    const struct tmpfs *fs = instance;
    out->block_size = 4096;
    out->blocks = fs->limit / 4096;
    out->free = (fs->limit - fs->used) / 4096;
    return true;
}

const struct vfs_ops tmpfs_ops = {
    .type     = "tmpfs",
    .root     = tmpfs_root,
    .lookup   = tmpfs_lookup,
    .list     = tmpfs_list,
    .read     = tmpfs_read,
    .create   = tmpfs_create,
    .write    = tmpfs_write,
    .truncate = tmpfs_truncate,
    .remove   = tmpfs_remove,
    .rename   = tmpfs_rename,
    .symlink  = tmpfs_symlink,
    .setattr  = tmpfs_setattr,
    .unmount  = tmpfs_unmount,
    .usage    = tmpfs_usage,
    .shared_reads = true,       /* reads only copy; changes have the mount alone */
};
