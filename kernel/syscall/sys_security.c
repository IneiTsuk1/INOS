/* System calls that decide what a program may do: its user and group, its
   capabilities, what it gave up (deny), and which modules the kernel loads. */
#include "syscall_internal.h"
#include "caps.h"
#include "module.h"
#include "path.h"
#include "thread.h"

/* ---- Users ------------------------------------------------------------------- */

int64_t sys_getuid(struct interrupt_frame *f) { (void)f; return process_current()->uid; }
int64_t sys_geteuid(struct interrupt_frame *f) { (void)f; return process_current()->euid; }
int64_t sys_getgid(struct interrupt_frame *f) { (void)f; return process_current()->gid; }
int64_t sys_getegid(struct interrupt_frame *f) { (void)f; return process_current()->egid; }

/* With CAP_USERS (root), any id; anyone else only back to its real id. */
int64_t sys_setuid(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint32_t id = (uint32_t)ARG1;
    if (caps_have(CAP_USERS)) t->uid = t->euid = id;
    else if (id == t->uid) t->euid = id;
    else return -EPERM;
    return 0;
}

int64_t sys_seteuid(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint32_t id = (uint32_t)ARG1;
    if (id != t->uid && !caps_have(CAP_USERS)) return -EPERM;
    t->euid = id;
    return 0;
}

int64_t sys_setgid(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint32_t id = (uint32_t)ARG1;
    if (caps_have(CAP_USERS)) t->gid = t->egid = id;
    else if (id == t->gid) t->egid = id;
    else return -EPERM;
    return 0;
}

int64_t sys_setegid(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint32_t id = (uint32_t)ARG1;
    if (id != t->gid && !caps_have(CAP_USERS)) return -EPERM;
    t->egid = id;
    return 0;
}

/* ---- Capabilities ------------------------------------------------------------ */

/* capabilities(what, caps): see CAPS_ in inos/abi.h. Gives a set of CAP_ bits. */
int64_t sys_capabilities(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint32_t caps = (uint32_t)ARG2;
    if (ARG2 & ~(uint64_t)CAP_ALL) return -EINVAL;
    switch (ARG1) {
    case CAPS_NOW:
        return caps ? -EINVAL : (int64_t)caps_of(t);
    case CAPS_LIMIT:
        __atomic_fetch_or(&t->caps_dropped, CAP_ALL & ~caps, __ATOMIC_SEQ_CST);
        return caps_limit_of(t);
    case CAPS_KEEP:
        if (!caps_have(caps)) return -EPERM;
        t->caps_kept = caps;
        return caps;
    }
    return -EINVAL;
}

/* deny(what, flags): give up rights (DENY_ bits), now or at the next execve
   or spawn. There is no way back. Returns all that the program has given up
   by now. */
int64_t sys_deny(struct interrupt_frame *f) {
    struct thread *t = process_current();
    if ((ARG1 & ~(uint64_t)DENY_ALL) || (ARG2 & ~(uint64_t)DENY_AT_EXEC)) return -EINVAL;
    if (ARG2 & DENY_AT_EXEC) __atomic_fetch_or(&t->denied_at_exec, (uint32_t)ARG1, __ATOMIC_SEQ_CST);
    else caps_deny(t, (uint32_t)ARG1);
    return t->denied;
}

/* ---- Kernel modules ---------------------------------------------------------- */

/* module_load(path): the module's signature decides, not only who asks. */
int64_t sys_module_load(struct interrupt_frame *f) {
    char path[PATH_MAX];
    if (!caps_have(CAP_MODULES)) return -EPERM;
    int64_t error = user_path(ARG1, path);
    return error ? error : module_load(path);
}

int64_t sys_module_unload(struct interrupt_frame *f) {
    char name[MODULE_NAME_MAX];
    if (!caps_have(CAP_MODULES)) return -EPERM;
    int64_t error = copy_string_from_user(name, ARG1, sizeof(name));
    return error ? error : module_unload(name);
}
