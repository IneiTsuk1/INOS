#include "vfs.h"
#include "bcache.h"
#include "heap.h"
#include "mutex.h"
#include "path.h"
#include "perm.h"
#include "print.h"
#include "string.h"
#include "inos/errno.h"

#define MAX_MOUNTS 24                /* root, /fat, /tmp, /proc, /dev, and disks */
#define MOUNT_PATH_MAX 32
#define SOURCE_MAX 16
#define FILE_LOCKS 16                /* per mount, a power of two */

struct vfs_mount {
    bool used;
    char path[MOUNT_PATH_MAX];      /* "/" or "/fat": no '/' at the end */
    size_t length;
    char source[SOURCE_MAX];        /* "ata0", "tmpfs" */
    const struct vfs_ops *ops;
    void *fs;                       /* the driver's instance */
    /* Item 4: each mount has its own lock, so a slow disk does not hold up
       the others. Lookups, listings and reads take it shared (if the
       driver allows that: shared_reads); every change takes it alone. */
    struct rwmutex lock;
    /* Item 85: files that are written at the same time, if the driver can do
       that (file_key), hold the mount shared, and one of these alone.
       Reading a file holds its lock shared. Two files may share a lock:
       then they take turns. */
    struct rwmutex files[FILE_LOCKS];
    int users;                      /* nodes held (open files, mappings), also of a file system
                                       that was pulled out: the slot is free once it is 0 */
    bool no_set_ids;                /* VFS_NO_SET_IDS */
    bool read_only;                 /* VFS_READ_ONLY */
    uint32_t generation;            /* new for every mount in this slot */
};

static uint32_t next_generation = 1;

/* Note in a node which mount it came from. */
static void stamp(struct vfs_node *node, struct vfs_mount *m) {
    node->mount = m;
    node->mount_generation = m ? m->generation : 0;
}

static struct vfs_mount mounts[MAX_MOUNTS];

uint64_t vfs_device(const struct vfs_node *node) {
    return node->mount ? (uint64_t)(node->mount - mounts) + 1 : 0;
}

/* The table itself: every VFS call holds it shared while it uses a mount;
   mount and unmount take it alone. Lock order: table, then one mount, then
   one of its files. */
static struct rwmutex table_lock;

/* The table's own fields. Mounting changes them with this held too (after
   the table), so that vfs_each_mount needs only this: /proc is read with the
   table held shared, and taking that again would wait for ever if a mount
   got in line in between. */
static struct mutex names_lock;

MUTEX_STATS(fs_table, &table_lock.stats, "fs mount table");
MUTEX_STATS(fs0, &mounts[0].lock.stats, "fs mount 0");
MUTEX_STATS(fs1, &mounts[1].lock.stats, "fs mount 1");
MUTEX_STATS(fs2, &mounts[2].lock.stats, "fs mount 2");
MUTEX_STATS(fs3, &mounts[3].lock.stats, "fs mount 3");
MUTEX_STATS(fs4, &mounts[4].lock.stats, "fs mount 4");
MUTEX_STATS(fs5, &mounts[5].lock.stats, "fs mount 5");
MUTEX_STATS(fs6, &mounts[6].lock.stats, "fs mount 6");
MUTEX_STATS(fs7, &mounts[7].lock.stats, "fs mount 7");

/* ---- Locking a mount ----------------------------------------------------- */

/* A mount locked by the caller, and how. */
struct held {
    struct vfs_mount *mount;
    bool alone;
    struct rwmutex *file;               /* a file's lock held too, or NULL */
    bool file_alone;
};

static void lock_mount(struct held *h, struct vfs_mount *m, bool alone) {
    h->mount = m;
    h->file = NULL;
    h->alone = alone || !m->ops->shared_reads;
    if (h->alone) rwmutex_write_lock(&m->lock);
    else rwmutex_read_lock(&m->lock);
}

/* Lock what reading or writing one file's data takes. */
static void lock_file(struct held *h, struct vfs_mount *m, const struct vfs_node *file, bool write) {
    bool own = m->ops->file_key != NULL;
    lock_mount(h, m, write && !own);
    if (!own) return;
    uint32_t key = (uint32_t)m->ops->file_key(file);
    h->file = &m->files[(key * 2654435761u >> 16) & (FILE_LOCKS - 1)];     /* Knuth's multiplier */
    h->file_alone = write;
    if (write) rwmutex_write_lock(h->file);
    else rwmutex_read_lock(h->file);
}

static void unlock_mount(struct held *h) {
    if (h->mount == NULL) return;
    if (h->file && h->file_alone) rwmutex_write_unlock(h->file);
    else if (h->file) rwmutex_read_unlock(h->file);
    h->file = NULL;
    if (h->alone) rwmutex_write_unlock(&h->mount->lock);
    else rwmutex_read_unlock(&h->mount->lock);
    h->mount = NULL;
}

/* The mount a node belongs to, if it is still mounted. Called with the
   table held. Nodes the VFS gave out know their mount; one made by a
   driver for a listing is found by its instance. */
static struct vfs_mount *mount_of(const struct vfs_node *node) {
    struct vfs_mount *m = node->mount;
    /* The generation catches a node kept (not held) past an unmount, when
       the slot has been used again. */
    if (m != NULL) {
        return m->used && m->fs == node->fs && m->generation == node->mount_generation ? m : NULL;
    }
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && mounts[i].fs == node->fs && mounts[i].ops == node->ops) return &mounts[i];
    }
    return NULL;
}

/* ---- The mount table ------------------------------------------------------ */

/* Which mount does `path` (starting with '/') belong to? The longest
   match wins, so "/fat/x" goes to "/fat", not to "/". */
static struct vfs_mount *mount_for(const char *path) {
    struct vfs_mount *best = NULL;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        struct vfs_mount *m = &mounts[i];
        if (!m->used) continue;
        bool match;
        if (m->length == 1) {
            match = true;                               /* "/" holds everything */
        } else {
            match = strncmp(path, m->path, m->length) == 0 &&
                    (path[m->length] == '\0' || path[m->length] == '/');
        }
        if (match && (best == NULL || m->length > best->length)) best = m;
    }
    return best;
}

static struct vfs_mount *mount_at(const char *full) {
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].used && strcmp(mounts[i].path, full) == 0) return &mounts[i];
    }
    return NULL;
}

int vfs_mount(const char *path, const struct vfs_ops *ops, void *fs, const char *source, int flags) {
    char full[PATH_MAX];
    if (!path_resolve("/", path, full) || strlen(full) >= MOUNT_PATH_MAX) return -EINVAL;
    rwmutex_write_lock(&table_lock);
    int result = 0;
    struct vfs_mount *slot = NULL;
    for (int i = 0; i < MAX_MOUNTS && slot == NULL; i++) {
        if (!mounts[i].used && __atomic_load_n(&mounts[i].users, __ATOMIC_ACQUIRE) == 0) slot = &mounts[i];
    }
    if (mount_at(full)) result = -EBUSY;
    else if (slot == NULL) result = -ENOSPC;
    else {
        mutex_lock(&names_lock);
        size_t length = strlen(full);
        memcpy(slot->path, full, length + 1);
        slot->length = length;
        size_t n = strlen(source);
        if (n >= SOURCE_MAX) n = SOURCE_MAX - 1;
        memcpy(slot->source, source, n);
        slot->source[n] = '\0';
        slot->ops = ops;
        slot->fs = fs;
        slot->no_set_ids = flags & VFS_NO_SET_IDS;
        slot->read_only = flags & VFS_READ_ONLY;
        slot->generation = next_generation++;
        slot->used = true;
        mutex_unlock(&names_lock);
    }
    rwmutex_write_unlock(&table_lock);
    return result;
}

/* Take a mount out of the table, and let its driver finish. We hold the table
   alone, so nobody is inside it: every call holds the table. */
static void take_away(struct vfs_mount *m) {
    const struct vfs_ops *ops = m->ops;
    void *fs = m->fs;
    mutex_lock(&names_lock);
    m->used = false;
    m->fs = NULL;
    m->ops = NULL;
    mutex_unlock(&names_lock);
    if (ops->unmount) ops->unmount(fs);
}

int vfs_unmount(const char *path) {
    char full[PATH_MAX];
    if (!path_resolve("/", path, full)) return -EINVAL;
    if (strcmp(full, "/") == 0) return -EBUSY;          /* everything lives under it */
    rwmutex_write_lock(&table_lock);
    struct vfs_mount *m = mount_at(full);
    int result = 0;
    if (m == NULL) {
        result = -EINVAL;
    } else if (__atomic_load_n(&m->users, __ATOMIC_ACQUIRE) > 0) {
        result = -EBUSY;
    } else {
        /* Another mount inside it ("/mnt/a" inside "/mnt") goes first. */
        for (int i = 0; i < MAX_MOUNTS; i++) {
            struct vfs_mount *inner = &mounts[i];
            if (inner->used && inner != m && strncmp(inner->path, m->path, m->length) == 0 &&
                inner->path[m->length] == '/') result = -EBUSY;
        }
    }
    if (result == 0) take_away(m);
    rwmutex_write_unlock(&table_lock);
    return result;
}

int vfs_unmount_lost(const char *source) {
    int result = -EINVAL;
    rwmutex_write_lock(&table_lock);
    for (int i = 0; i < MAX_MOUNTS; i++) {
        struct vfs_mount *m = &mounts[i];
        if (!m->used || strcmp(m->source, source) != 0) continue;
        result = m->length == 1 ? -EBUSY : 0;
        if (result) break;
        kprintf_error("VFS: %s was pulled out while it was mounted at %s: its last changes may be lost\n",
                      m->source, m->path);
        take_away(m);
    }
    rwmutex_write_unlock(&table_lock);
    return result;
}

bool vfs_may_set_ids(const struct vfs_node *file) {
    return file->mount == NULL || !file->mount->no_set_ids;
}

bool vfs_read_only(const struct vfs_node *node) {
    return node->mount != NULL && node->mount->read_only;
}

static void sync_all(bool commit_only) {
    rwmutex_read_lock(&table_lock);
    for (int i = 0; i < MAX_MOUNTS; i++) {
        struct vfs_mount *m = &mounts[i];
        if (!m->used || m->read_only || m->ops->sync == NULL) continue;
        struct held h;
        lock_mount(&h, m, !m->ops->shared_sync);
        bool ok = commit_only && m->ops->commit ? m->ops->commit(m->fs) : m->ops->sync(m->fs);
        if (!ok) kprintf_error("vfs: could not sync %s\n", m->path);
        unlock_mount(&h);
    }
    rwmutex_read_unlock(&table_lock);
}

void vfs_sync(void) {
    sync_all(false);
}

void vfs_commit(void) {
    sync_all(true);
}

void vfs_each_mount(void (*fn)(const char *path, const char *type, const char *source,
                               int users, bool read_only, void *context), void *context) {
    mutex_lock(&names_lock);
    for (int i = 0; i < MAX_MOUNTS; i++) {
        struct vfs_mount *m = &mounts[i];
        if (m->used) fn(m->path, m->ops->type, m->source, m->users, m->read_only, context);
    }
    mutex_unlock(&names_lock);
}

static void print_mount(const char *path, const char *type, const char *source, int users,
                        bool read_only, void *context) {
    (void)context;
    kprintf("  %s  (%s on %s%s", path, type, source, read_only ? ", read-only" : "");
    if (users) kprintf(", %d in use", users);
    kprintf(")\n");
}

void vfs_list_mounts(void) {
    vfs_each_mount(print_mount, NULL);
}

void vfs_hold(struct vfs_node *node) {
    rwmutex_read_lock(&table_lock);
    struct vfs_mount *m = mount_of(node);
    stamp(node, m);                     /* release finds it without the table */
    if (m == NULL) node->fs = NULL;     /* unmounted just now: it is never found again */
    if (m) __atomic_add_fetch(&m->users, 1, __ATOMIC_ACQ_REL);
    rwmutex_read_unlock(&table_lock);
}

void vfs_hold_again(const struct vfs_node *node) {
    if (node->mount) __atomic_add_fetch(&node->mount->users, 1, __ATOMIC_ACQ_REL);
}

void vfs_release(const struct vfs_node *node) {
    /* Held, so still mounted: no table lock needed. */
    if (node->mount) __atomic_sub_fetch(&node->mount->users, 1, __ATOMIC_ACQ_REL);
}

/* ---- Finding files -------------------------------------------------------- */

/* Walk `path` one name at a time from the root of its mount. When a name
   is a symbolic link, put the link's text in its place and start again,
   unless it is the last name and `follow_last` is false.

   Called with the table held. With h->mount NULL, it locks the mount the
   walk is in (alone if `alone`), moving the lock along if a link leads to
   another mount, and returns with the final one still locked, even on
   failure (unlock_mount does nothing if none is). With h->mount already
   set, it stays in that mount and fails if the path leads elsewhere.
   `resolved` (PATH_MAX bytes, may be NULL) gets the path it ended at. */
static bool walk(const char *path, struct vfs_node *out, bool follow_last, struct held *h,
                 bool alone, char *resolved) {
    char full[PATH_MAX];
    /* "docs/x" means "/docs/x"; this also takes out "." and "..". */
    if (!path_resolve("/", path, full)) return false;
    bool pinned = h->mount != NULL;

    int hops = 0;
restart:;
    struct vfs_mount *m = mount_for(full);
    if (m == NULL) return false;
    if (h->mount != m) {
        if (pinned) return false;                       /* another file system */
        unlock_mount(h);
        lock_mount(h, m, alone);
    }
    m->ops->root(m->fs, out);
    stamp(out, m);

    const char *p = full + (m->length == 1 ? 0 : m->length);
    while (*p != '\0') {
        while (*p == '/') p++;
        if (*p == '\0') break;
        const char *name = p;
        size_t name_length = 0;
        while (p[name_length] != '\0' && p[name_length] != '/') name_length++;
        if (!out->is_directory) return false;       /* "hello.txt/x" makes no sense */
        if (!perm_may(out, PERM_EXEC)) return false;    /* may not pass through it */
        struct vfs_node next;
        if (!out->ops->lookup(out, name, name_length, &next)) return false;
        stamp(&next, m);
        p += name_length;

        const char *rest = p;
        while (*rest == '/') rest++;
        bool last = *rest == '\0';
        if (vfs_is_link(&next) && (!last || follow_last)) {
            if (++hops > VFS_MAX_LINK_HOPS) return false;   /* a loop */
            /* new path = the directory we are in + the link's text + the rest.
               path_resolve keeps an absolute target as it is, and joins a
               relative one onto the directory. */
            char target[PATH_MAX], joined[PATH_MAX * 2], dir[PATH_MAX];
            if (next.size == 0 || next.size >= sizeof(target) ||
                next.ops->read(&next, 0, target, next.size) != (int64_t)next.size) return false;
            target[next.size] = '\0';
            size_t dir_length = name - full;            /* "/home/" for "/home/link" */
            memcpy(dir, full, dir_length);
            dir[dir_length] = '\0';
            size_t target_length = next.size, rest_length = strlen(p);
            memcpy(joined, target, target_length);
            memcpy(joined + target_length, p, rest_length + 1);   /* p starts with '/' or is "" */
            if (!path_resolve(dir_length ? dir : "/", joined, full)) return false;
            goto restart;
        }
        *out = next;
    }
    if (resolved) memcpy(resolved, full, PATH_MAX);
    return true;
}

static bool find(const char *path, struct vfs_node *out, bool follow_last, char *real) {
    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    bool found = walk(path, out, follow_last, &h, false, real);
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return found;
}

bool vfs_find(const char *path, struct vfs_node *out) {
    return find(path, out, true, NULL);
}

bool vfs_find_real(const char *path, struct vfs_node *out, char *real) {
    return find(path, out, true, real);
}

bool vfs_find_link(const char *path, struct vfs_node *out) {
    return find(path, out, false, NULL);
}

bool vfs_usage(const char *path, struct vfs_usage *out) {
    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    struct vfs_node node;
    bool found = walk(path, &node, true, &h, false, NULL);
    if (found) {
        memset(out, 0, sizeof(*out));
        out->type = h.mount->ops->type;
        if (h.mount->ops->usage) found = h.mount->ops->usage(h.mount->fs, out);
        if (h.mount->read_only) out->read_only = true;
    }
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return found;
}

/* The last name of "/mnt/usb": "usb". */
static const char *last_name(const char *path) {
    const char *name = path;
    for (const char *p = path; *p; p++) if (*p == '/' && p[1]) name = p + 1;
    return name;
}

bool vfs_list(const char *path, vfs_visit visit, void *context) {
    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    struct vfs_node dir;
    char full[PATH_MAX];
    bool ok = walk(path, &dir, true, &h, false, full) && dir.is_directory;
    if (ok) dir.ops->list(&dir, visit, context);
    /* A mount point inside this directory shows in it even if the file
       system below has no such directory ("/fat" on the root disk). */
    size_t length = ok ? strlen(full) : 0;
    for (int i = 0; ok && i < MAX_MOUNTS; i++) {
        struct vfs_mount *m = &mounts[i];
        if (!m->used || m->length <= 1 || m == h.mount) continue;
        const char *name = last_name(m->path);
        size_t parent_length = (size_t)(name - m->path) - 1;
        bool child = parent_length == (length == 1 ? 0 : length) &&
                     strncmp(m->path, full, parent_length) == 0;
        if (!child) continue;
        struct vfs_node existing, root;
        if (dir.ops->lookup(&dir, name, strlen(name), &existing)) continue;
        /* Mounts nest from parent to child only, so holding both cannot
           deadlock with another listing. */
        struct held inner;
        lock_mount(&inner, m, false);
        m->ops->root(m->fs, &root);
        unlock_mount(&inner);
        stamp(&root, m);
        size_t n = strlen(name);
        if (n >= VFS_NAME_MAX) n = VFS_NAME_MAX - 1;
        memcpy(root.name, name, n);
        root.name[n] = '\0';
        if (!visit(&root, context)) break;
    }
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return ok;
}

bool vfs_list_node(const struct vfs_node *dir, vfs_visit visit, void *context) {
    if (!dir->is_directory) return false;
    rwmutex_read_lock(&table_lock);
    struct vfs_mount *m = mount_of(dir);
    if (m) {
        struct held h;
        lock_mount(&h, m, false);
        dir->ops->list(dir, visit, context);
        unlock_mount(&h);
    }
    rwmutex_read_unlock(&table_lock);
    return m != NULL;
}

int64_t vfs_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    if (file->is_directory) return -1;
    if (!file->ops->live) {
        if (offset >= file->size) return 0;               /* past the end */
        if (length > file->size - offset) length = file->size - offset;
    }
    rwmutex_read_lock(&table_lock);
    struct vfs_mount *m = mount_of(file);
    int64_t result = -1;
    if (m) {
        struct held h;
        lock_file(&h, m, file, false);
        result = file->ops->read(file, offset, buffer, length);
        unlock_mount(&h);
    }
    rwmutex_read_unlock(&table_lock);
    return result;
}

/* The same for a file that is made while we read it: in one go, so that its
   beginning and its end belong together. */
static uint8_t *read_live(struct vfs_node *file) {
    for (uint64_t room = file->size + 1024;; room *= 2) {
        uint8_t *data = kmalloc(room);
        if (data == NULL) return NULL;
        int64_t n = vfs_read(file, 0, data, room);
        if (n >= 0 && (uint64_t)n < room) {
            data[n] = '\0';
            file->size = (uint64_t)n;
            return data;
        }
        kfree(data);
        if (n < 0) return NULL;
    }
}

uint8_t *vfs_read_file(struct vfs_node *file) {
    if (!file->is_directory && file->ops->live) return read_live(file);
    uint8_t *data = kmalloc(file->size + 1);
    if (data == NULL) return NULL;
    if (vfs_read(file, 0, data, file->size) != (int64_t)file->size) {
        kfree(data);
        return NULL;
    }
    data[file->size] = '\0';                              /* handy for text files */
    return data;
}

/* ---- Changing things ------------------------------------------------------ */

/* Split "/docs/notes.txt" into the directory "/docs" (copied into `parent`)
   and the name "notes.txt" (returned, pointing into `path`). */
static const char *split_path(const char *path, char *parent, size_t parent_size) {
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/') length--;      /* "dir/" -> "dir" */
    size_t slash = length;
    while (slash > 0 && path[slash - 1] != '/') slash--;
    if (slash >= parent_size) return NULL;
    memcpy(parent, path, slash);
    parent[slash] = '\0';
    return path + slash;
}

/* The name part ends at a '/' or at the end. */
static size_t name_length(const char *name) {
    size_t n = 0;
    while (name[n] != '\0' && name[n] != '/') n++;
    return n;
}

/* Is `full` (a resolved path) a mount point? Those are not files that can
   be made, deleted or renamed. */
static bool is_mount_point(const char *parent_full, const char *name, size_t length) {
    char full[PATH_MAX];
    size_t p = strlen(parent_full);
    if (p + 1 + length >= PATH_MAX) return false;
    memcpy(full, parent_full, p);
    if (p > 1) full[p++] = '/';
    else p = 1;
    memcpy(full + p, name, length);
    full[p + length] = '\0';
    return mount_at(full) != NULL;
}

bool vfs_create(const char *path, bool directory, struct vfs_node *out) {
    char parent_path[256], full[PATH_MAX];
    const char *name = split_path(path, parent_path, sizeof(parent_path));
    if (name == NULL) return false;
    size_t length = name_length(name);
    if (length == 0 || length >= VFS_NAME_MAX) return false;

    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    struct vfs_node parent, existing;
    bool ok = walk(parent_path, &parent, true, &h, true, full) && parent.is_directory &&
              parent.ops->create != NULL && !h.mount->read_only &&
              !is_mount_point(full, name, length) &&
              !parent.ops->lookup(&parent, name, length, &existing) &&
              parent.ops->create(&parent, name, length, directory, out);
    if (ok) stamp(out, h.mount);
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return ok;
}

/* Run a change on a node's mount, with the mount to itself. NULL if it may not
   be changed. */
static struct vfs_mount *lock_node_alone(const struct vfs_node *node, struct held *h) {
    rwmutex_read_lock(&table_lock);
    struct vfs_mount *m = mount_of(node);
    if (m == NULL || m->read_only) {
        rwmutex_read_unlock(&table_lock);
        return NULL;
    }
    lock_mount(h, m, true);
    return m;
}

static void unlock_node(struct held *h) {
    unlock_mount(h);
    rwmutex_read_unlock(&table_lock);
}

int64_t vfs_write(struct vfs_node *file, uint64_t offset, const void *buffer, uint64_t length) {
    if (file->is_directory || file->ops->write == NULL) return -1;
    rwmutex_read_lock(&table_lock);
    struct vfs_mount *m = mount_of(file);
    int64_t result = -1;
    if (m && !m->read_only) {
        struct held h;
        lock_file(&h, m, file, true);
        result = file->ops->write(file, offset, buffer, length);
        unlock_mount(&h);
    }
    rwmutex_read_unlock(&table_lock);
    return result;
}

bool vfs_map_page(const struct vfs_node *file, uint64_t offset, bool shared, struct vfs_page *out) {
    if (file->is_directory || file->ops->map_page == NULL) return false;
    rwmutex_read_lock(&table_lock);
    struct vfs_mount *m = mount_of(file);
    bool ok = false;
    if (m && !(shared && m->read_only)) {
        /* Until the cache has it, the file must not give the block away. */
        struct held h;
        lock_file(&h, m, file, false);
        ok = file->ops->map_page(file, offset, shared, out);
        unlock_mount(&h);
    }
    rwmutex_read_unlock(&table_lock);
    return ok;
}

void vfs_page_written(const struct vfs_node *file, uint64_t offset, const struct vfs_page *page) {
    rwmutex_read_lock(&table_lock);
    struct vfs_mount *m = mount_of(file);
    if (m) {
        struct held h;
        lock_file(&h, m, file, true);
        file->ops->page_written(file, offset, page);
        unlock_mount(&h);
    }
    rwmutex_read_unlock(&table_lock);
}

void vfs_unmap_page(const struct vfs_page *page) {
    bcache_unmap(page->disk, page->lba, page->frame);
}

bool vfs_truncate(struct vfs_node *file) {
    if (file->is_directory || file->ops->truncate == NULL) return false;
    struct held h;
    if (lock_node_alone(file, &h) == NULL) return false;
    bool ok = file->ops->truncate(file);
    unlock_node(&h);
    return ok;
}

bool vfs_setattr(struct vfs_node *node, uint16_t mode, uint32_t uid, uint32_t gid) {
    if (node->ops->setattr == NULL) return false;
    struct held h;
    if (lock_node_alone(node, &h) == NULL) return false;
    bool ok = node->ops->setattr(node, mode, uid, gid);
    unlock_node(&h);
    return ok;
}

bool vfs_remove(const char *path) {
    char parent_path[256], full[PATH_MAX];
    const char *name = split_path(path, parent_path, sizeof(parent_path));
    if (name == NULL) return false;
    size_t length = name_length(name);
    if (length == 0) return false;                     /* "/" cannot be removed */

    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    struct vfs_node parent, target;
    bool ok = walk(parent_path, &parent, true, &h, true, full) && parent.is_directory &&
              parent.ops->remove != NULL && !h.mount->read_only &&
              /* A mount point, such as /fat, is not a file that can be deleted. */
              !is_mount_point(full, name, length) &&
              parent.ops->lookup(&parent, name, length, &target);
    if (ok) ok = parent.ops->remove(&parent, name, length);
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return ok;
}

bool vfs_rename(const char *from, const char *to) {
    char from_parent[256], to_parent[256], from_full[PATH_MAX], to_full[PATH_MAX];
    const char *from_name = split_path(from, from_parent, sizeof(from_parent));
    const char *to_name = split_path(to, to_parent, sizeof(to_parent));
    if (from_name == NULL || to_name == NULL) return false;
    size_t from_length = name_length(from_name), to_length = name_length(to_name);
    if (from_length == 0 || to_length == 0 || to_length >= VFS_NAME_MAX) return false;

    /* A directory cannot move inside itself: "mv /a /a/b" would cut it off. */
    size_t n = strlen(from);
    if (strncmp(to, from, n) == 0 && to[n] == '/') return false;

    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    struct vfs_node source_dir, target_dir, existing;
    /* The second walk stays in the mount the first one locked: both ends
       must be on one file system. */
    bool ok = walk(from_parent, &source_dir, true, &h, true, from_full) &&
              walk(to_parent, &target_dir, true, &h, true, to_full) && target_dir.is_directory &&
              source_dir.ops->rename != NULL && !h.mount->read_only &&
              !is_mount_point(from_full, from_name, from_length) &&
              !is_mount_point(to_full, to_name, to_length) &&
              source_dir.ops->lookup(&source_dir, from_name, from_length, &existing) &&
              !target_dir.ops->lookup(&target_dir, to_name, to_length, &existing) &&
              source_dir.ops->rename(&source_dir, from_name, from_length,
                                     &target_dir, to_name, to_length);
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return ok;
}

bool vfs_symlink(const char *target, const char *path) {
    char parent_path[256], full[PATH_MAX];
    const char *name = split_path(path, parent_path, sizeof(parent_path));
    if (name == NULL) return false;
    size_t length = name_length(name), target_length = strlen(target);
    if (length == 0 || length >= VFS_NAME_MAX) return false;
    if (target_length == 0 || target_length >= PATH_MAX) return false;

    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    struct vfs_node parent, existing, made;
    bool ok = walk(parent_path, &parent, true, &h, true, full) && parent.is_directory &&
              parent.ops->symlink != NULL && !h.mount->read_only &&
              !is_mount_point(full, name, length) &&
              !parent.ops->lookup(&parent, name, length, &existing) &&
              parent.ops->symlink(&parent, name, length, target, &made);
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return ok;
}

bool vfs_link(const char *existing, const char *path) {
    char parent_path[256], full[PATH_MAX];
    const char *name = split_path(path, parent_path, sizeof(parent_path));
    if (name == NULL) return false;
    size_t length = name_length(name);
    if (length == 0 || length >= VFS_NAME_MAX) return false;

    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    struct vfs_node file, parent, taken;
    bool ok = walk(existing, &file, true, &h, true, NULL) && !file.is_directory &&
              walk(parent_path, &parent, true, &h, true, full) && parent.is_directory &&
              file.fs == parent.fs &&                    /* one file system */
              parent.ops->link != NULL && !h.mount->read_only &&
              !is_mount_point(full, name, length) &&
              !parent.ops->lookup(&parent, name, length, &taken) &&
              parent.ops->link(&parent, name, length, &file);
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return ok;
}

int64_t vfs_readlink(const char *path, char *buffer, size_t size) {
    rwmutex_read_lock(&table_lock);
    struct held h = { .mount = NULL };
    struct vfs_node link;
    int64_t result = -1;
    if (walk(path, &link, false, &h, false, NULL) && vfs_is_link(&link) && link.size < size) {
        result = link.ops->read(&link, 0, buffer, link.size);
        if (result >= 0) buffer[result] = '\0';
    }
    unlock_mount(&h);
    rwmutex_read_unlock(&table_lock);
    return result;
}
