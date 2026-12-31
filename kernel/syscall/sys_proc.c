/* System calls for processes: how they start and end, priorities, limits,
   sessions and groups, and the CPUs they may use. (Scheduling classes and
   reservations are in sys_sched.c, a program's threads in sys_thread.c.) */
#include "syscall_internal.h"
#include "caps.h"
#include "cpu.h"
#include "heap.h"
#include "lock.h"
#include "path.h"
#include "perm.h"
#include "print.h"
#include "process.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "user.h"

/* End the running program with `code`, telling whoever waits for it. */
__attribute__((noreturn)) void exit_program(int64_t code) {
    struct thread *t = thread_current();
    struct thread *p = thread_process(t);
    if (p != t) {
        /* exit() in one of a program's threads ends the program, with
           this code: its first thread reports it (thread_exit). Unless
           the program is ending already: then the first word stands. */
        lock_acquire(&p->files_lock);           /* one exit() wins (any short lock of the process does) */
        bool first = !p->group_exiting && !__atomic_load_n(&p->threads_ending, __ATOMIC_SEQ_CST);
        if (first) {
            p->group_exit_code = (int)code;
            p->group_exiting = true;
        }
        lock_release(&p->files_lock);
        if (first) thread_kill_signal(p->id, SIGKILL);
        thread_exit();
    }
    if (t->exit_code) *t->exit_code = code;
    if (t->status) t->status->signal = 0;        /* it exited: no signal ended it */
    if (t->prints_for == NULL && t->status == NULL) {   /* started with "start": say so */
        kprintf("[kernel] thread %d exited with code %ld\n", t->id, code);
    }
    thread_exit();                               /* closes its files too */
}

__attribute__((noreturn)) void exit_program_signal(int sig) {
    struct thread *t = thread_current();
    if (t->owner) {
        /* One of a program's threads: the signal ends the program, unless
           it is ending already (and this is its first thread's kill). */
        if (!__atomic_load_n(&t->owner->threads_ending, __ATOMIC_SEQ_CST)) {
            thread_kill_signal(t->owner->id, sig);
        }
        thread_exit();
    }
    if (t->exit_code) *t->exit_code = 128 + sig;  /* as Unix shells report it */
    if (t->status) t->status->signal = sig;
    if (t->prints_for == NULL && t->status == NULL) {
        kprintf("[kernel] thread %d ended by signal %d\n", t->id, sig);
    }
    thread_exit();
}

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
