/* System calls for processes, memory, signals and users. The table that
   points here is in syscall.c; docs/syscalls.md describes each call. */
#include "syscall_internal.h"
#include "caps.h"
#include "heap.h"
#include "mmap.h"
#include "process.h"
#include "signal.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "cpu.h"
#include "user.h"
#include "timer.h"
#include "inos/abi.h"
#include "perm.h"
#include "inos/errno.h"

/* ---- Processes ----------------------------------------------------------- */

int64_t sys_exit(struct interrupt_frame *f) {
    exit_program((int64_t)(ARG1 & 0xFF));       /* POSIX keeps the low 8 bits */
}

int64_t sys_fork(struct interrupt_frame *f) {
    return process_fork(f);
}

/* Copy a NULL-ended array of string pointers (argv or envp) from the
   program into `out`, after `*used` bytes, counting them in *count. */
static int64_t copy_strings(uint64_t array, char *out, uint32_t *used, uint32_t *count) {
    if (array == 0) return 0;                   /* Linux allows NULL: no strings */
    for (int i = 0;; i++) {
        uint64_t pointer;
        if (!copy_from_user(&pointer, array + (uint64_t)i * 8, 8)) return -EFAULT;
        if (pointer == 0) return 0;
        int64_t error = copy_string_from_user(out + *used, pointer, ARG_MAX - *used);
        if (error == -ENAMETOOLONG) return -E2BIG;
        if (error) return error;
        *used += (uint32_t)strlen(out + *used) + 1;
        (*count)++;
    }
}

int64_t sys_execve(struct interrupt_frame *f) {
    if (perm_denied(DENY_PROGRAMS)) return -EPERM;
    char path[PATH_MAX];
    int64_t error = copy_string_from_user(path, ARG1, sizeof(path));
    if (error) return error;
    if (path[0] == '\0') return -ENOENT;
    struct program_args pa = { kmalloc(ARG_MAX), 0, 0, 0 };
    if (pa.strings == NULL) return -ENOMEM;
    error = copy_strings(ARG2, pa.strings, &pa.length, &pa.argc);
    if (!error) error = copy_strings(ARG3, pa.strings, &pa.length, &pa.envc);
    if (!error && pa.argc == 0) {
        /* No argv[0] (Linux allows it): give the program its path, so
           argv[0] is never missing. The environment moves up. */
        size_t n = strlen(path) + 1;
        if (pa.length + n > ARG_MAX) error = -E2BIG;
        else {
            memmove(pa.strings + n, pa.strings, pa.length);
            memcpy(pa.strings, path, n);
            pa.length += (uint32_t)n;
            pa.argc = 1;
        }
    }
    if (!error) error = process_execve(path, &pa);   /* returns only on failure */
    program_args_free(&pa);
    return error;
}

int64_t sys_waitpid(struct interrupt_frame *f) {
    int status = 0;
    if (ARG2 && !copy_to_user(ARG2, &status, sizeof(status))) return -EFAULT;  /* check first */
    int64_t found = process_waitpid((int64_t)ARG1, &status, (int)ARG3);
    if (found > 0 && ARG2 && !copy_to_user(ARG2, &status, sizeof(status))) return -EFAULT;
    return found;
}

int64_t sys_getpid(struct interrupt_frame *f) {
    (void)f;
    return process_current()->id;
}

int64_t sys_getppid(struct interrupt_frame *f) {
    (void)f;
    return process_current()->parent_id;
}

int64_t sys_kill(struct interrupt_frame *f) {
    return signal_kill((int64_t)ARG1, ARG2);
}

int64_t sys_sched_yield(struct interrupt_frame *f) {
    (void)f;
    thread_yield();
    return 0;
}

/* Which process `who` names for PRIO_PROCESS: 0 is the caller. */
static int64_t priority_target(uint64_t which, uint64_t who) {
    if (which != PRIO_PROCESS) return -EINVAL;  /* groups and users: not yet */
    if (who > 0x7FFFFFFF) return -ESRCH;        /* nor may it look like an error of ours */
    return who == 0 ? process_current()->id : (int64_t)who;
}

/* sched_setaffinity(pid, size, mask): as Linux, the mask is a bit array
   in memory, CPU n in bit n; inos reads its first 8 bytes (64 CPUs).
   pid 0 is the caller. */
int64_t sys_sched_setaffinity(struct interrupt_frame *f) {
    int id = ARG1 == 0 ? thread_current()->id : (int)ARG1;
    if (ARG2 < sizeof(uint64_t)) return -EINVAL;
    uint64_t mask;
    if (!copy_from_user(&mask, ARG3, sizeof(mask))) return -EFAULT;
    if (!thread_may_act_on(id)) return -EPERM;  /* another user's program (item 71) */
    return thread_set_affinity(id, mask);
}

/* sched_getaffinity(pid, size, mask): returns the bytes written (8). */
int64_t sys_sched_getaffinity(struct interrupt_frame *f) {
    int id = ARG1 == 0 ? thread_current()->id : (int)ARG1;
    if (ARG2 < sizeof(uint64_t)) return -EINVAL;
    uint64_t mask = thread_get_affinity(id);
    if (mask == 0) return -ESRCH;
    if (!copy_to_user(ARG3, &mask, sizeof(mask))) return -EFAULT;
    return sizeof(mask);
}

/* getcpu(&cpu, &node, 0): the CPU the caller runs on now (it may have
   moved by the time it looks). Either pointer may be 0. */
int64_t sys_getcpu(struct interrupt_frame *f) {
    unsigned cpu = (unsigned)cpu_current()->index, node = 0;
    if (ARG1 && !copy_to_user(ARG1, &cpu, sizeof(cpu))) return -EFAULT;
    if (ARG2 && !copy_to_user(ARG2, &node, sizeof(node))) return -EFAULT;
    return 0;
}

int64_t sys_getpriority(struct interrupt_frame *f) {
    int64_t id = priority_target(ARG1, ARG2);
    if (id < 0) return id;
    int nice = thread_get_nice((int)id);
    if (nice == -1000) return -ESRCH;
    return 20 - nice;               /* as Linux: never negative; the library undoes it */
}

int64_t sys_setpriority(struct interrupt_frame *f) {
    int64_t id = priority_target(ARG1, ARG2);
    if (id < 0) return id;
    int nice = (int)(int64_t)ARG3;
    if (nice < -10) nice = -10;     /* inos has -10 to 10: anything else is clamped */
    if (nice > 10) nice = 10;
    if (!thread_may_act_on((int)id)) return -EPERM;     /* another user's program (item 71) */
    if (nice < 0 && !caps_have(CAP_RESOURCES)) return -EPERM;
    return thread_set_nice((int)id, nice) ? 0 : -ESRCH;
}

int64_t sys_getrlimit(struct interrupt_frame *f) {
    if (ARG1 >= RLIMIT_NLIMITS) return -EINVAL;
    struct rlimit r = process_current()->limits[ARG1];
    return copy_to_user(ARG2, &r, sizeof(r)) ? 0 : -EFAULT;
}

int64_t sys_setrlimit(struct interrupt_frame *f) {
    struct thread *t = process_current();
    struct rlimit r;
    if (ARG1 >= RLIMIT_NLIMITS) return -EINVAL;
    if (!copy_from_user(&r, ARG2, sizeof(r))) return -EFAULT;
    if (r.rlim_cur > r.rlim_max) return -EINVAL;
    if (r.rlim_max > t->limits[ARG1].rlim_max && !caps_have(CAP_RESOURCES)) return -EPERM;
    if (ARG1 == RLIMIT_NOFILE && r.rlim_max > MAX_FILES) return -EPERM;   /* the table's size */
    if (ARG1 == RLIMIT_DATA) {
        uint64_t most = USER_HEAP_MAX * 4096;
        t->heap_limit = r.rlim_cur < most ? r.rlim_cur : most;
    }
    t->limits[ARG1] = r;
    return 0;
}

int64_t sys_setsid(struct interrupt_frame *f) {
    (void)f;
    struct thread *t = process_current();
    if (t->group == t->id) return -EPERM;       /* already a group leader */
    t->sid = t->group = t->id;
    return t->id;
}

int64_t sys_getsid(struct interrupt_frame *f) {
    if (ARG1 == 0) return process_current()->sid;
    int sid = thread_sid_of((int)ARG1);
    return sid < 0 ? -ESRCH : sid;
}

int64_t sys_setpgid(struct interrupt_frame *f) {
    struct thread *me = process_current();
    int id = ARG1 == 0 ? me->id : (int)ARG1;
    int pgid = ARG2 == 0 ? id : (int)ARG2;
    if (pgid < 0) return -EINVAL;
    /* Only ourselves or a child of ours. */
    if (id != me->id && !process_is_child(me, id)) return -ESRCH;
    return thread_set_pgid(id, pgid, me->sid);
}

int64_t sys_getpgid(struct interrupt_frame *f) {
    if (ARG1 == 0) return process_current()->group;
    int pgid = thread_pgid_of((int)ARG1);
    return pgid < 0 ? -ESRCH : pgid;
}

int64_t sys_spawn(struct interrupt_frame *f) {
    struct spawn_request r;
    char path[PATH_MAX], args[ARGS_MAX];
    if (perm_denied(DENY_PROGRAMS)) return -EPERM;
    if (!copy_from_user(&r, ARG1, sizeof(r))) return -EFAULT;
    int64_t error = copy_string_from_user(path, r.path, sizeof(path));
    if (error) return error;
    if (r.args == 0) args[0] = '\0';
    else if ((error = copy_string_from_user(args, r.args, sizeof(args)))) return error == -ENAMETOOLONG ? -E2BIG : error;
    if (r.nice < -10 || r.nice > 10) return -EINVAL;
    /* As setpriority; but a child may have the priority we have ourselves. */
    if (r.nice < 0 && r.nice < thread_current()->nice && !caps_have(CAP_RESOURCES)) return -EPERM;
    for (int i = 0; i < 3; i++) {
        if (r.fds[i] >= MAX_FILES || (r.fds[i] >= 0 && process_current()->files[r.fds[i]] == NULL)) {
            return -EBADF;
        }
    }
    return process_spawn(path, args, r.fds, r.nice);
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

/* ---- Memory ------------------------------------------------------------- */

int64_t sys_mmap(struct interrupt_frame *f) {
    return vm_mmap(ARG1, ARG2, (int)ARG3, (int)ARG4, (int)(int64_t)ARG5, ARG6);
}

int64_t sys_munmap(struct interrupt_frame *f) {
    return vm_munmap(ARG1, ARG2);
}

int64_t sys_mprotect(struct interrupt_frame *f) {
    return vm_mprotect(ARG1, ARG2, (int)ARG3);
}

int64_t sys_brk(struct interrupt_frame *f) {
    return vm_brk(ARG1);
}

int64_t sys_mlock(struct interrupt_frame *f) {
    if (ARG2 > UINT64_MAX - (ARG1 & 0xFFF)) return -EINVAL;
    return vm_range_call(ARG1 & ~0xFFFull, ARG2 + (ARG1 & 0xFFF), VM_MLOCK);
}

int64_t sys_munlock(struct interrupt_frame *f) {
    if (ARG2 > UINT64_MAX - (ARG1 & 0xFFF)) return -EINVAL;
    return vm_range_call(ARG1 & ~0xFFFull, ARG2 + (ARG1 & 0xFFF), VM_MUNLOCK);
}

int64_t sys_msync(struct interrupt_frame *f) {
    if ((ARG3 & MS_ASYNC) && (ARG3 & MS_SYNC)) return -EINVAL;
    return vm_range_call(ARG1, ARG2, VM_MSYNC);
}

int64_t sys_madvise(struct interrupt_frame *f) {
    switch (ARG3) {
    case MADV_NORMAL: case MADV_RANDOM: case MADV_SEQUENTIAL:
        return vm_range_call(ARG1, ARG2, VM_ADVICE);     /* nothing to do */
    case MADV_WILLNEED:
        return vm_range_call(ARG1, ARG2, VM_WILLNEED);
    case MADV_DONTNEED:
        return vm_range_call(ARG1, ARG2, VM_DONTNEED);
    case MADV_HUGEPAGE:
        return vm_range_call(ARG1, ARG2, VM_HUGEPAGE);
    case MADV_NOHUGEPAGE:
        return vm_range_call(ARG1, ARG2, VM_NOHUGEPAGE);
    case MADV_PAGEOUT:
        return vm_range_call(ARG1, ARG2, VM_PAGEOUT);
    }
    return -EINVAL;
}

int64_t sys_vmstat(struct interrupt_frame *f) {
    struct vm_stats st;
    vm_stats(&st);
    return copy_to_user(ARG1, &st, sizeof(st)) ? 0 : -EFAULT;
}

/* ---- Signals ------------------------------------------------------------ */

int64_t sys_sigaction(struct interrupt_frame *f) {
    struct inos_sigaction act, old;
    if (ARG2 && !copy_from_user(&act, ARG2, sizeof(act))) return -EFAULT;
    int64_t error = signal_action((int)ARG1, ARG2 ? &act : NULL, ARG3 ? &old : NULL);
    if (error) return error;
    if (ARG3 && !copy_to_user(ARG3, &old, sizeof(old))) return -EFAULT;
    return 0;
}

int64_t sys_sigprocmask(struct interrupt_frame *f) {
    uint64_t set, old;
    if (ARG2 && !copy_from_user(&set, ARG2, sizeof(set))) return -EFAULT;
    int64_t error = signal_procmask((int)ARG1, ARG2 ? &set : NULL, &old);
    if (error) return error;
    if (ARG3 && !copy_to_user(ARG3, &old, sizeof(old))) return -EFAULT;
    return 0;
}

int64_t sys_sigpending(struct interrupt_frame *f) {
    struct thread *t = thread_current();
    uint64_t set = t->signals_pending & t->signal_mask;     /* blocked and waiting */
    return copy_to_user(ARG1, &set, sizeof(set)) ? 0 : -EFAULT;
}

int64_t sys_sigsuspend(struct interrupt_frame *f) {
    struct thread *t = thread_current();
    uint64_t mask;
    if (!copy_from_user(&mask, ARG1, sizeof(mask))) return -EFAULT;
    t->saved_mask = t->signal_mask;             /* the handler's sigreturn puts it back */
    t->saved_mask_valid = true;
    t->signal_mask = (uint32_t)mask & ~UNBLOCKABLE;
    return signal_wait_any();
}

int64_t sys_sigaltstack(struct interrupt_frame *f) {
    struct inos_stack ss, old;
    if (ARG1 && !copy_from_user(&ss, ARG1, sizeof(ss))) return -EFAULT;
    int64_t error = signal_altstack(ARG1 ? &ss : NULL, ARG2 ? &old : NULL, f->rsp);
    if (error) return error;
    if (ARG2 && !copy_to_user(ARG2, &old, sizeof(old))) return -EFAULT;
    return 0;
}

int64_t sys_pause(struct interrupt_frame *f) {
    (void)f;
    return signal_wait_any();
}

int64_t sys_alarm(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint64_t now = timer_ticks();
    uint64_t left = t->alarm_tick > now ? (t->alarm_tick - now + 99) / 100 : 0;   /* seconds */
    uint64_t seconds = ARG1 < UINT32_MAX ? ARG1 : UINT32_MAX;      /* 136 years: no overflow */
    thread_set_alarm(t, seconds ? now + seconds * 100 : 0);     /* 100 ticks a second */
    return (int64_t)left;
}

/* ---- Users ---------------------------------------------------------------- */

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
