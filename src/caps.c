#include "caps.h"
#include "manifest.h"
#include "perm.h"
#include "string.h"
#include "thread.h"
#include "trace.h"
#include "vfs.h"

uint32_t caps_limit_of(const struct thread *p) {
    return CAP_ALL & ~p->caps_dropped;
}

uint32_t caps_as(const struct thread *p, uint32_t uid) {
    return (uid == 0 ? CAP_ALL : p->caps_kept) & caps_limit_of(p);
}

uint32_t caps_of(const struct thread *p) {
    return caps_as(p, p->euid);
}

bool caps_have(uint32_t caps) {
    const struct thread *p = process_current();
    return p == NULL || (caps_of(p) & caps) == caps;
}

void caps_deny(struct thread *p, uint32_t denied) {
    if (denied == 0) return;
    /* Another thread of the program may do the same now. */
    __atomic_fetch_or(&p->denied, denied, __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&p->caps_dropped, CAP_MANAGE, __ATOMIC_SEQ_CST);
}

void caps_inherit(const struct thread *parent, struct thread *child) {
    child->uid = parent->uid;
    child->euid = parent->euid;
    child->gid = parent->gid;
    child->egid = parent->egid;
    child->denied = parent->denied;
    child->denied_at_exec = parent->denied_at_exec;
    child->caps_dropped = parent->caps_dropped;
    child->caps_kept = parent->caps_kept;
    memcpy(child->app, parent->app, sizeof(child->app));
    memcpy(child->program, parent->program, sizeof(child->program));
}

/* Not looking at the debugger, which may go away before the program starts. */
bool caps_secure_start(const struct thread *t, const struct vfs_node *file) {
    bool sets_ids = !t->denied && !t->caps_dropped && (file->mode & (PERM_SETUID | PERM_SETGID)) != 0;
    return sets_ids || t->euid != t->uid || t->egid != t->gid;
}

/* A set-user-id program runs as its file's owner, a set-group-id one as
   its group (item 71): how /bin/su and /bin/passwd may do what their
   users may not, under the rules those programs keep. */
static void apply_set_ids(struct thread *t, const struct vfs_node *file) {
    /* It gave up rights: nothing may give it others. And a set-user-id
       program never runs with only some of root's: it might not notice that
       it could not change its user, and go on as root. */
    if (t->denied || t->caps_dropped) return;
    /* Nor a program that a debugger controls: it would give the debugger's user
       the rights of that file's owner. */
    if (trace_active(t)) return;
    if (!vfs_may_set_ids(file)) return;     /* on a stick, which anyone may have made */
    if (file->mode & PERM_SETUID) t->euid = file->uid;
    if (file->mode & PERM_SETGID) t->egid = file->gid;
}

void caps_new_program(struct thread *t, const struct vfs_node *file, const struct program_app *app) {
    caps_deny(t, t->denied_at_exec | app->denied);
    memcpy(t->app, app->folder, sizeof(t->app));
    memcpy(t->program, app->path, sizeof(t->program));
    t->denied_at_exec = 0;
    apply_set_ids(t, file);
}
