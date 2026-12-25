#include "perm.h"
#include "thread.h"

/* What the checks look at: a file, or shared memory. */
struct owned {
    uint32_t uid, gid;
    uint16_t mode;
    bool is_directory;
};

static struct owned node_owned(const struct vfs_node *n) {
    return (struct owned){ n->uid, n->gid, n->mode, n->is_directory };
}

static bool may(const struct owned *n, int mask, uint32_t uid, uint32_t gid) {
    if (uid == 0) {
        /* Root reads and writes anything, and searches any directory; but
           a file is only run if someone may run it. */
        if (!(mask & PERM_EXEC) || n->is_directory) return true;
        return (n->mode & 0111) != 0;
    }
    unsigned bits;
    if (uid == n->uid) bits = (n->mode >> 6) & 7;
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
    return may(n, mask & ~as_anyone, uid, gid);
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

bool perm_root(void) {
    struct thread *p = process_current();
    return p == NULL || p->euid == 0;
}

bool perm_owns(const struct vfs_node *node) {
    struct thread *p = process_current();
    if (perm_denied(DENY_WRITE)) return false;
    return p == NULL || p->euid == 0 || p->euid == node->uid;
}

bool perm_sticky_ok(const struct vfs_node *dir, const struct vfs_node *entry) {
    if (!(dir->mode & PERM_STICKY)) return true;
    if (perm_denied(DENY_WRITE)) return false;
    struct thread *p = process_current();
    return p == NULL || p->euid == 0 || p->euid == entry->uid || p->euid == dir->uid;
}
