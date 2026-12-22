#include "perm.h"
#include "thread.h"

static bool may(const struct vfs_node *n, int mask, uint32_t uid, uint32_t gid) {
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

bool perm_may(const struct vfs_node *node, int mask) {
    struct thread *p = process_current();
    return p == NULL || may(node, mask, p->euid, p->egid);
}

bool perm_may_real(const struct vfs_node *node, int mask) {
    struct thread *p = process_current();
    return p == NULL || may(node, mask, p->uid, p->gid);
}

bool perm_root(void) {
    struct thread *p = process_current();
    return p == NULL || p->euid == 0;
}

bool perm_owns(const struct vfs_node *node) {
    struct thread *p = process_current();
    return p == NULL || p->euid == 0 || p->euid == node->uid;
}

bool perm_sticky_ok(const struct vfs_node *dir, const struct vfs_node *entry) {
    if (!(dir->mode & PERM_STICKY)) return true;
    struct thread *p = process_current();
    return p == NULL || p->euid == 0 || p->euid == entry->uid || p->euid == dir->uid;
}
