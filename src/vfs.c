#include "vfs.h"
#include "heap.h"
#include "mutex.h"
#include "path.h"
#include "print.h"
#include "string.h"

#define MAX_MOUNTS 4
#define MOUNT_PATH_MAX 32

struct mount {
    char path[MOUNT_PATH_MAX];      /* "/" or "/fat": no '/' at the end */
    size_t length;
    const struct vfs_ops *ops;
};

static struct mount mounts[MAX_MOUNTS];
static int mount_count;

/* One file system operation at a time: the drivers keep shared buffers,
   and the shell and user programs can both use files. A disk read can
   take milliseconds, so this is a mutex (step 36): threads that wait for
   it sleep, and interrupts stay on while it is held. */
static struct mutex fs_lock;
MUTEX_STATS(fs, &fs_lock, "file system");

bool vfs_mount(const char *path, const struct vfs_ops *ops) {
    size_t length = strlen(path);
    if (mount_count == MAX_MOUNTS || path[0] != '/' || length >= MOUNT_PATH_MAX) return false;
    struct mount *m = &mounts[mount_count++];
    memcpy(m->path, path, length + 1);
    m->length = length;
    m->ops = ops;
    return true;
}

void vfs_list_mounts(void) {
    for (int i = 0; i < mount_count; i++) {
        kprintf("  %s  (%s)\n", mounts[i].path, mounts[i].ops->type);
    }
}

/* Which mount does `path` (starting with '/') belong to? The longest
   match wins, so "/fat/x" goes to "/fat", not to "/". */
static struct mount *mount_for(const char *path) {
    struct mount *best = NULL;
    for (int i = 0; i < mount_count; i++) {
        struct mount *m = &mounts[i];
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

/* Walk `path` one name at a time from the root of its mount. When a name
   is a symbolic link, put the link's text in its place and start again,
   unless it is the last name and `follow_last` is false. */
static bool find_unlocked(const char *path, struct vfs_node *out, bool follow_last) {
    char full[PATH_MAX];
    /* "docs/x" means "/docs/x"; this also takes out "." and "..". */
    if (!path_resolve("/", path, full)) return false;

    int hops = 0;
restart:;
    struct mount *m = mount_for(full);
    if (m == NULL) return false;
    m->ops->root(out);

    const char *p = full + (m->length == 1 ? 0 : m->length);
    while (*p != '\0') {
        while (*p == '/') p++;
        if (*p == '\0') break;
        const char *name = p;
        size_t name_length = 0;
        while (p[name_length] != '\0' && p[name_length] != '/') name_length++;
        if (!out->is_directory) return false;       /* "hello.txt/x" makes no sense */
        struct vfs_node next;
        if (!out->ops->lookup(out, name, name_length, &next)) return false;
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
    return true;
}

bool vfs_find(const char *path, struct vfs_node *out) {
    mutex_lock(&fs_lock);
    bool found = find_unlocked(path, out, true);
    mutex_unlock(&fs_lock);
    return found;
}

bool vfs_find_link(const char *path, struct vfs_node *out) {
    mutex_lock(&fs_lock);
    bool found = find_unlocked(path, out, false);
    mutex_unlock(&fs_lock);
    return found;
}

bool vfs_list(const char *path, vfs_visit visit, void *context) {
    mutex_lock(&fs_lock);
    struct vfs_node dir;
    bool ok = find_unlocked(path, &dir, true) && dir.is_directory;
    if (ok) dir.ops->list(&dir, visit, context);
    mutex_unlock(&fs_lock);
    return ok;
}

int64_t vfs_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    if (file->is_directory) return -1;
    if (offset >= file->size) return 0;                   /* past the end */
    if (length > file->size - offset) length = file->size - offset;
    mutex_lock(&fs_lock);
    int64_t result = file->ops->read(file, offset, buffer, length);
    mutex_unlock(&fs_lock);
    return result;
}

uint8_t *vfs_read_file(const struct vfs_node *file) {
    uint8_t *data = kmalloc(file->size + 1);
    if (data == NULL) return NULL;
    if (vfs_read(file, 0, data, file->size) != (int64_t)file->size) {
        kfree(data);
        return NULL;
    }
    data[file->size] = '\0';                              /* handy for text files */
    return data;
}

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

bool vfs_create(const char *path, bool directory, struct vfs_node *out) {
    char parent_path[256];
    const char *name = split_path(path, parent_path, sizeof(parent_path));
    if (name == NULL) return false;
    size_t length = name_length(name);
    if (length == 0 || length >= VFS_NAME_MAX) return false;

    mutex_lock(&fs_lock);
    struct vfs_node parent, existing;
    bool ok = find_unlocked(parent_path, &parent, true) && parent.is_directory &&
              parent.ops->create != NULL &&
              !parent.ops->lookup(&parent, name, length, &existing) &&
              parent.ops->create(&parent, name, length, directory, out);
    mutex_unlock(&fs_lock);
    return ok;
}

int64_t vfs_write(struct vfs_node *file, uint64_t offset, const void *buffer, uint64_t length) {
    if (file->is_directory || file->ops->write == NULL) return -1;
    mutex_lock(&fs_lock);
    int64_t result = file->ops->write(file, offset, buffer, length);
    mutex_unlock(&fs_lock);
    return result;
}

bool vfs_truncate(struct vfs_node *file) {
    if (file->is_directory || file->ops->truncate == NULL) return false;
    mutex_lock(&fs_lock);
    bool ok = file->ops->truncate(file);
    mutex_unlock(&fs_lock);
    return ok;
}

bool vfs_remove(const char *path) {
    char parent_path[256];
    const char *name = split_path(path, parent_path, sizeof(parent_path));
    if (name == NULL) return false;
    size_t length = name_length(name);
    if (length == 0) return false;                     /* "/" cannot be removed */

    mutex_lock(&fs_lock);
    struct vfs_node parent, target;
    bool ok = find_unlocked(parent_path, &parent, true) && parent.is_directory &&
              parent.ops->remove != NULL &&
              parent.ops->lookup(&parent, name, length, &target);
    /* A mount point, such as /fat, is not a file that can be deleted. */
    for (int i = 0; ok && i < mount_count; i++) {
        if (strncmp(mounts[i].path, path, mounts[i].length) == 0 &&
            path[mounts[i].length] == '\0' && mounts[i].length > 1) ok = false;
    }
    if (ok) ok = parent.ops->remove(&parent, name, length);
    mutex_unlock(&fs_lock);
    return ok;
}

bool vfs_rename(const char *from, const char *to) {
    char from_parent[256], to_parent[256];
    const char *from_name = split_path(from, from_parent, sizeof(from_parent));
    const char *to_name = split_path(to, to_parent, sizeof(to_parent));
    if (from_name == NULL || to_name == NULL) return false;
    size_t from_length = name_length(from_name), to_length = name_length(to_name);
    if (from_length == 0 || to_length == 0 || to_length >= VFS_NAME_MAX) return false;

    /* A directory cannot move inside itself: "mv /a /a/b" would cut it off. */
    size_t n = strlen(from);
    if (strncmp(to, from, n) == 0 && to[n] == '/') return false;

    mutex_lock(&fs_lock);
    struct vfs_node source_dir, target_dir, existing;
    bool ok = mount_for(from) == mount_for(to) &&          /* one file system */
              find_unlocked(from_parent, &source_dir, true) &&
              find_unlocked(to_parent, &target_dir, true) && target_dir.is_directory &&
              source_dir.ops->rename != NULL &&
              source_dir.ops->lookup(&source_dir, from_name, from_length, &existing) &&
              !target_dir.ops->lookup(&target_dir, to_name, to_length, &existing) &&
              source_dir.ops->rename(&source_dir, from_name, from_length,
                                     &target_dir, to_name, to_length);
    mutex_unlock(&fs_lock);
    return ok;
}

bool vfs_symlink(const char *target, const char *path) {
    char parent_path[256];
    const char *name = split_path(path, parent_path, sizeof(parent_path));
    if (name == NULL) return false;
    size_t length = name_length(name), target_length = strlen(target);
    if (length == 0 || length >= VFS_NAME_MAX) return false;
    if (target_length == 0 || target_length >= PATH_MAX) return false;

    mutex_lock(&fs_lock);
    struct vfs_node parent, existing, made;
    bool ok = find_unlocked(parent_path, &parent, true) && parent.is_directory &&
              parent.ops->symlink != NULL &&
              !parent.ops->lookup(&parent, name, length, &existing) &&
              parent.ops->symlink(&parent, name, length, target, &made);
    mutex_unlock(&fs_lock);
    return ok;
}

bool vfs_link(const char *existing, const char *path) {
    char parent_path[256];
    const char *name = split_path(path, parent_path, sizeof(parent_path));
    if (name == NULL) return false;
    size_t length = name_length(name);
    if (length == 0 || length >= VFS_NAME_MAX) return false;

    mutex_lock(&fs_lock);
    struct vfs_node file, parent, taken;
    bool ok = find_unlocked(existing, &file, true) && !file.is_directory &&
              find_unlocked(parent_path, &parent, true) && parent.is_directory &&
              file.ops == parent.ops &&                  /* one file system */
              parent.ops->link != NULL &&
              !parent.ops->lookup(&parent, name, length, &taken) &&
              parent.ops->link(&parent, name, length, &file);
    mutex_unlock(&fs_lock);
    return ok;
}

int64_t vfs_readlink(const char *path, char *buffer, size_t size) {
    mutex_lock(&fs_lock);
    struct vfs_node link;
    int64_t result = -1;
    if (find_unlocked(path, &link, false) && vfs_is_link(&link) && link.size < size) {
        result = link.ops->read(&link, 0, buffer, link.size);
        if (result >= 0) buffer[result] = '\0';
    }
    mutex_unlock(&fs_lock);
    return result;
}

void vfs_lock_stats(uint64_t *taken, uint64_t *waited) {
    *taken = fs_lock.taken;
    *waited = fs_lock.waited;
}
