#include "perm.h"
#include "caps.h"
#include "path.h"
#include "string.h"
#include "thread.h"
#include "inos/errno.h"

/* What the checks look at: a file, or shared memory. */
struct owned {
    uint32_t uid, gid;
    uint16_t mode;
    bool is_directory;
};

static struct owned node_owned(const struct vfs_node *n) {
    return (struct owned){ n->uid, n->gid, n->mode, n->is_directory };
}

static bool may(const struct owned *n, int mask, uint32_t uid, uint32_t gid, uint32_t caps) {
    if (caps & CAP_FILES) mask &= ~(PERM_READ | PERM_WRITE);
    if (caps & CAP_READ_FILES) mask &= ~PERM_READ;
    /* Those two also search any directory; but a file is only run if
       someone may run it. */
    if ((caps & (CAP_FILES | CAP_READ_FILES)) && (n->is_directory || (n->mode & 0111))) mask &= ~PERM_EXEC;
    unsigned bits;
    if (uid == 0) bits = n->mode & 7;           /* being root is not enough: see perm.h */
    else if (uid == n->uid) bits = (n->mode >> 6) & 7;
    else if (gid == n->gid) bits = (n->mode >> 3) & 7;
    else bits = n->mode & 7;
    return ((unsigned)mask & bits) == (unsigned)mask;
}

/* `may`, for a process that may have given up reading or writing its user's
   files (SYS_DENY): for those it has only what everyone has. */
static bool process_may(const struct thread *p, const struct owned *n, int mask, uint32_t uid, uint32_t gid) {
    int as_anyone = mask & ((p->denied & DENY_READ ? PERM_READ | PERM_EXEC : 0) |
                            (p->denied & DENY_WRITE ? PERM_WRITE : 0));
    if ((unsigned)as_anyone & ~(unsigned)n->mode) return false;
    return may(n, mask & ~as_anyone, uid, gid, caps_as(p, uid));
}

bool perm_denied(uint32_t what) {
    struct thread *p = process_current();
    return p != NULL && (p->denied & what) != 0;
}

bool perm_may(const struct vfs_node *node, int mask) {
    struct thread *p = process_current();
    struct owned n = node_owned(node);
    return p == NULL || process_may(p, &n, mask, p->euid, p->egid);
}

bool perm_may_real(const struct vfs_node *node, int mask) {
    struct thread *p = process_current();
    struct owned n = node_owned(node);
    return p == NULL || process_may(p, &n, mask, p->uid, p->gid);
}

bool perm_may_ids(uint32_t uid, uint32_t gid, uint16_t mode, int mask) {
    struct thread *p = process_current();
    struct owned n = { uid, gid, mode, false };
    return p == NULL || process_may(p, &n, mask, p->euid, p->egid);
}

bool perm_owns_id(uint32_t uid) {
    struct thread *p = process_current();
    if (perm_denied(DENY_WRITE)) return false;
    return p == NULL || (caps_of(p) & CAP_FILES) || (p->euid == uid && uid != 0);
}

bool perm_owns(const struct vfs_node *node) {
    return perm_owns_id(node->uid);
}

bool perm_sticky_ok(const struct vfs_node *dir, const struct vfs_node *entry) {
    if (!(dir->mode & PERM_STICKY)) return true;
    return perm_owns_id(entry->uid) || perm_owns_id(dir->uid);
}

int64_t path_error(const char *path) {
    /* Up from the end to the first directory that is there. In a loop: a path
       can be 63 names deep, and once this called itself for each, any program
       could run the kernel out of stack with a stat(). */
    char at[PATH_MAX], parent[PATH_MAX];
    struct vfs_node n;
    memcpy(at, path, strlen(path) + 1);
    for (;;) {
        parent_of(at, parent);
        if (vfs_find(parent, &n)) break;
        if (strcmp(parent, "/") == 0) return -ENOENT;
        memcpy(at, parent, sizeof(at));
    }
    if (!n.is_directory) return -ENOTDIR;
    return perm_may(&n, PERM_EXEC) ? -ENOENT : -EACCES;     /* may not look inside */
}
