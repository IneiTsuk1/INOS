#include "process.h"
#include "caps.h"
#include "fpu.h"
#include "cpu.h"
#include "heap.h"
#include "idt.h"
#include "lock.h"
#include "manifest.h"
#include "mmap.h"
#include "path.h"
#include "perm.h"
#include "string.h"
#include "syscall.h"
#include "syscall_internal.h"
#include "thread.h"
#include "tlb.h"
#include "trace.h"
#include "user.h"
#include "vfs.h"
#include "vmm.h"
#include "inos/abi.h"
#include "inos/errno.h"

/* Guards every child_status, and every thread's list of children. */
static struct lock process_lock;
LOCK_STATS(process, &process_lock, "processes");
/* Parents waiting for a child: woken whenever any program ends. */
static struct wait_queue waiting_parents;

static void status_put(struct child_status *st) {
    if (st && __atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(st);
}

/* The program `given` names, and its app. */
static bool find_program(const char *cwd, const char *given, struct vfs_node *file, struct program_app *app) {
    char path[PATH_MAX];
    bool found = false;
    bool bare = true;
    for (const char *c = given; *c; c++) if (*c == '/') bare = false;
    if (bare && strlen(given) + 6 < sizeof(path)) {
        memcpy(path, "/bin/", 5);                /* a bare name: a program in /bin */
        memcpy(path + 5, given, strlen(given) + 1);
        found = manifest_find_program(path, file, app);
    }
    if (!found) found = path_resolve(cwd, given, path) && manifest_find_program(path, file, app);
    return found && !file->is_directory;
}

/* A record for a new child, at the end of its parent's list: one reference for
   the parent, one for the child. Until name_child the child has no number, and
   only waitpid(-1) can wait for it. There may be as many children as there is
   memory for. NULL if there is none. */
static struct child_status *new_child_record(struct thread *me) {
    struct child_status *st = kmalloc(sizeof(*st));
    if (st == NULL) return NULL;
    memset(st, 0, sizeof(*st));
    st->id = -1;
    st->parent_id = me->id;
    st->code = 139;                             /* a crash, until it says otherwise */
    st->signal = SIGSEGV;
    st->refs = 2;
    lock_acquire(&process_lock);
    struct child_status **end = &me->children;
    while (*end) end = &(*end)->next;
    *end = st;
    lock_release(&process_lock);
    return st;
}

/* Take a record out of its parent's list, with process_lock held. */
static void unlink_child(struct thread *parent, struct child_status *st) {
    struct child_status **at = &parent->children;
    while (*at != st) at = &(*at)->next;
    *at = st->next;
    st->next = NULL;
}

/* Its number, before it first runs: from then on it may end at any time, and
   another thread of the parent wait for it and free the record. */
static void name_child(struct child_status *st, int id) {
    lock_acquire(&process_lock);
    st->id = id;
    lock_release(&process_lock);
}

/* The child was not made after all. */
static void drop_child_record(struct thread *me, struct child_status *st) {
    lock_acquire(&process_lock);
    unlink_child(me, st);
    wait_queue_wake_all(&waiting_parents);      /* a waitpid(-1) may have counted on it */
    lock_release(&process_lock);
    kfree(st);
}

bool process_is_child(struct thread *parent, int id) {
    bool found = false;
    lock_acquire(&process_lock);
    for (const struct child_status *st = parent->children; st && !found; st = st->next) {
        found = st->id == id && !st->attached;
    }
    lock_release(&process_lock);
    return found;
}

/* What a child takes from its parent, for spawn and fork alike. */
static void inherit_process(const struct thread *parent, struct thread *child,
                            struct child_status *st) {
    child->group = parent->group;               /* Ctrl+C reaches it too */
    child->sid = parent->sid;
    child->parent_id = parent->id;
    caps_inherit(parent, child);
    child->umask = parent->umask;
    child->affinity = parent->affinity;         /* as Linux: fork and spawn keep it */
    child->limit.percent = parent->limit.percent;   /* the same limit, for itself alone */
    child->times = parent->times;               /* a time command counts children too */
    cpu_times_get(child->times);
    memcpy(child->limits, parent->limits, sizeof(child->limits));
    child->status = st;
    child->exit_code = &st->code;
}

struct spawn_setup {
    struct thread *parent;
    const int *fds;
    int nice;
    struct child_status *status;
};

/* Before the child first runs: its files, priority and status record. */
static bool setup_child(struct thread *child, void *arg) {
    struct spawn_setup *s = arg;
    if (!syscall_inherit_files(s->parent, child, s->fds)) return false;
    child->nice = s->nice;
    thread_inherit_sched(child, s->parent);
    inherit_process(s->parent, child, s->status);
    child->heap_limit = s->parent->heap_limit;
    name_child(s->status, child->id);
    return true;
}

int64_t process_spawn(const char *path, const char *args, const int fds[3], int nice) {
    struct thread *me = process_current();
    struct vfs_node file;
    struct program_app app;
    if (!find_program(me->cwd, path, &file, &app)) return -ENOENT;
    if (!perm_may(&file, PERM_EXEC)) return -EACCES;
    struct child_status *st = new_child_record(me);
    if (st == NULL) return -ENOMEM;

    struct spawn_setup setup = { me, fds, nice, st };
    struct program_io io = { me->prints_for, NULL, 0, me->keyboard_input, me->env, NULL,
                             setup_child, &setup, NULL };
    int id = user_run_program(file.name, &file, &app, args, me->cwd, &io);
    if (id < 0) {
        drop_child_record(me, st);
        return -ENOMEM;
    }
    return id;
}

/* ---- fork ------------------------------------------------------------------ */

/* The child's first moment: in the kernel, on its own stack, with a copy
   of the parent's system call frame. It goes back to user mode exactly
   where the parent was, with fork returning 0. */
static void fork_child_entry(void *arg) {
    struct interrupt_frame frame = *(struct interrupt_frame *)arg;
    thread_current()->start_frame = NULL;
    kfree(arg);
    __asm__ volatile ("cli");
    thread_current()->user_frame = &frame;
    thread_check_limits();                      /* a debugger may have stopped it already */
    trace_leave(&frame, false);
    enter_user_frame(&frame);
}

#define MSR_FS_BASE        0xC0000100
#define MSR_KERNEL_GS_BASE 0xC0000102

static uint64_t read_msr(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

int64_t process_fork(const struct interrupt_frame *frame) {
    /* POSIX: the child is a copy of the process with one thread, the one
       that called fork. Its registers and signal mask are the caller's;
       the rest is the process's (thread_process). */
    struct thread *caller = thread_current();
    struct thread *me = thread_process(caller);
    struct child_status *st = new_child_record(me);
    if (st == NULL) return -ENOMEM;
    struct interrupt_frame *start = kmalloc(sizeof(*start));
    if (start == NULL) {
        drop_child_record(me, st);
        return -ENOMEM;
    }
    *start = *frame;
    start->rax = 0;                             /* the child's fork() returns 0 */
    if (caller->trace_step) start->rflags &= ~0x100ull;     /* the debugger steps the parent only */

    struct thread *child = thread_create_paused(me->name, fork_child_entry, start);
    if (child == NULL) {
        kfree(start);
        drop_child_record(me, st);
        return -ENOMEM;
    }
    child->start_frame = start;
    /* The address space: every page shared, private ones copy-on-write.
       Our own writable pages just became read-only: drop them from the
       TLB. Our other threads must not change the map meanwhile. */
    bool locked = vm_enter(me);
    bool ok = vm_prepare_fork(me);
    child->address_space = ok ? vmm_fork_address_space(me->address_space) : 0;
    if (child->address_space) tlb_user_flush(me, 0, USER_SPACE_END);
    int pcid = 0;
    ok = child->address_space != 0 && (!tlb_have_pcid() || (pcid = pcid_alloc()) > 0);
    child->pcid = pcid > 0 ? pcid : 0;
    ok = ok && vm_copy_areas(me, child) && trace_fork(me, child);
    vm_leave(me, locked);
    ok = ok && syscall_fork_files(me, child);
    if (ok && me->input) {                      /* piped input not read yet: a copy */
        child->input = kmalloc(me->input_length + 1);
        if (child->input) memcpy(child->input, me->input, me->input_length);
        else ok = false;
    }
    if (!ok) {
        thread_discard(child);                  /* the idle thread frees it all */
        drop_child_record(me, st);
        return -ENOMEM;
    }
    child->input_length = me->input_length;
    child->input_offset = me->input_offset;
    child->keyboard_input = me->keyboard_input;
    child->prints_for = me->prints_for;
    child->nice = caller->nice;
    thread_inherit_sched(child, caller);
    child->fs_base = read_msr(MSR_FS_BASE);     /* ours, live: the fields are stale */
    fpu_fork(child);                            /* and our floating-point state */
    child->gs_base = read_msr(MSR_KERNEL_GS_BASE);
    memcpy(child->args, me->args, sizeof(child->args));
    memcpy(child->cwd, me->cwd, sizeof(child->cwd));
    memcpy(child->env, me->env, sizeof(child->env));
    /* Signals: the same handlers and mask; none pending (POSIX). */
    memcpy(child->signal_actions, me->signal_actions, sizeof(child->signal_actions));
    child->signal_mask = caller->signal_mask;
    child->signal_depth = caller->signal_depth;
    child->altstack_sp = caller->altstack_sp;
    child->altstack_size = caller->altstack_size;
    child->altstack_disabled = caller->altstack_disabled;
    inherit_process(me, child, st);
    child->affinity = caller->affinity;
    int id = child->id;
    name_child(st, id);
    thread_resume(child);
    return id;
}

/* ---- waiting --------------------------------------------------------------- */

/* Is the child behind `st` one that waitpid(id) asks about? */
static bool child_matches(struct child_status *st, int64_t id, int my_group) {
    if (id > 0) return st->id == id;
    if (id == -1) return true;
    int group = st->done ? st->pgid : thread_pgid_of(st->id);
    return id == 0 ? group == my_group : -(int64_t)group == id;     /* -id could overflow */
}

/* The POSIX wait status for an ended child. */
static int wait_status(const struct child_status *st) {
    if (st->signal) return st->signal & 0x7f;
    return (st->code & 0xff) << 8;
}

int64_t process_waitpid(int64_t id, int *status, int options) {
    struct thread *me = thread_current();
    struct thread *p = thread_process(me);      /* the children are the process's */
    if (options & ~(WNOHANG | WUNTRACED | WCONTINUED)) return -EINVAL;
    bool interrupted = false;
    lock_acquire(&process_lock);
    for (;;) {
        bool have_child = false;
        for (struct child_status *st = p->children; st; st = st->next) {
            if (!child_matches(st, id, p->group)) continue;
            have_child = true;
            int found = st->id;
            if (st->done) {
                *status = wait_status(st);
                unlink_child(p, st);
                lock_release(&process_lock);
                status_put(st);
                return found;
            }
            if ((st->event == CHILD_STOPPED && (options & WUNTRACED)) || st->event == CHILD_TRACED) {
                st->event = 0;
                *status = (st->stop_signal << 8) | 0x7f;
                lock_release(&process_lock);
                return found;
            }
            if (st->event == CHILD_CONTINUED && (options & WCONTINUED)) {
                st->event = 0;
                *status = 0xffff;
                lock_release(&process_lock);
                return found;
            }
        }
        if (!have_child) {
            lock_release(&process_lock);
            return -ECHILD;
        }
        if (options & WNOHANG) {
            lock_release(&process_lock);
            return 0;
        }
        /* A signal ended the last sleep, and no child is ready: EINTR. (A
           child that ended along with the signal, as SIGCHLD does, is
           reported first.) */
        if (interrupted) {
            lock_release(&process_lock);
            return -EINTR;
        }
        /* Not yet: sleep until some program ends, then look again. */
        wait_queue_add(&waiting_parents, me);
        lock_release(&process_lock);
        bool ok = thread_block_interruptible();
        lock_acquire(&process_lock);
        wait_queue_remove(&waiting_parents, me);
        if (!ok) interrupted = true;
    }
}

int64_t process_wait(int64_t id, int *code) {
    int status;
    int64_t found = process_waitpid(id, &status, 0);
    if (found > 0) *code = (status & 0x7f) ? 128 + (status & 0x7f) : (status >> 8) & 0xff;
    return found;
}

/* Wake the parents and send SIGCHLD to this child's parent. */
/* With process_lock held (and released here). SIGCHLD is posted before
   the lock is let go, so a parent's waitpid that sees the change also has
   the signal pending, and its handler runs before waitpid returns (as on
   Unix). The lock order process_lock -> threads_lock is the only one. */
static void tell_parent(struct child_status *st, bool stop_or_continue) {
    int parent = st->parent_id;
    if (parent > 0) {
        (void)stop_or_continue;                  /* SA_NOCLDSTOP: see signal.c */
        thread_signal(parent, SIGCHLD);
    }
    wait_queue_wake_all(&waiting_parents);
    lock_release(&process_lock);
}

void process_ended(struct child_status *st) {
    if (st == NULL) return;
    lock_acquire(&process_lock);
    st->done = true;
    struct child_status *d = st->debugger;
    if (d) {                                    /* its debugger waits for it too */
        st->debugger = NULL;
        d->program = NULL;
        d->code = st->code;
        d->signal = st->signal;
        d->pgid = st->pgid;
        d->done = true;
        thread_signal(d->parent_id, SIGCHLD);
    }
    tell_parent(st, false);
    status_put(d);
    status_put(st);
}

void process_stopped(struct child_status *st, int sig) {
    lock_acquire(&process_lock);
    st->event = CHILD_STOPPED;
    st->stop_signal = sig;
    tell_parent(st, true);
}

void process_continued(struct child_status *st) {
    lock_acquire(&process_lock);
    st->event = CHILD_CONTINUED;
    tell_parent(st, true);
    status_put(st);                             /* the reference thread_signal took */
}

/* ---- For debuggers ----------------------------------------------------------- */

static int64_t get_status(struct thread *t, void *arg) {
    if (t->owner) return -EPERM;                /* a debugger names the program */
    *(struct child_status **)arg = t->status;
    return t->status ? 0 : -EPERM;
}

/* Program `id`'s own record. With process_lock held, until which it stays:
   whoever ends the program takes the record from the thread first, and frees it
   in process_ended. */
static int64_t status_of(int id, struct child_status **st) {
    *st = NULL;
    return thread_with(id, get_status, st);
}

int64_t process_watch(struct thread *debugger, int id) {
    struct child_status *own, *extra = kmalloc(sizeof(*extra));
    if (extra == NULL) return -ENOMEM;
    memset(extra, 0, sizeof(*extra));
    lock_acquire(&process_lock);
    int64_t error = status_of(id, &own);
    if (!error && (own->watched || own->debugger)) error = -EPERM;
    if (!error && own->parent_id == debugger->id) {
        own->watched = true;
    } else if (!error) {
        *extra = (struct child_status){ .id = id, .parent_id = debugger->id, .refs = 2, .watched = true,
                                        .attached = true, .program = own };
        own->debugger = extra;
        struct child_status **end = &debugger->children;
        while (*end) end = &(*end)->next;
        *end = extra;
        extra = NULL;
    }
    lock_release(&process_lock);
    kfree(extra);
    return error;
}

int64_t process_watch_me(struct thread *me) {
    lock_acquire(&process_lock);
    struct child_status *st = me->status;
    int64_t error = st == NULL || st->watched || st->debugger ? -EPERM : 0;
    if (!error) st->watched = st->started = true;
    lock_release(&process_lock);
    return error;
}

void process_unwatch_me(struct thread *me) {
    lock_acquire(&process_lock);
    if (me->status) me->status->watched = me->status->started = false;
    lock_release(&process_lock);
}

/* The record of program `id` that `debugger` waits for it with. */
static struct child_status *watched_record(struct thread *debugger, int id) {
    struct child_status *st = debugger->children;
    while (st && !(st->id == id && st->watched && !st->done)) st = st->next;
    return st;
}

void process_unwatch(struct thread *debugger, int id) {
    lock_acquire(&process_lock);
    struct child_status *st = watched_record(debugger, id), *extra = NULL;
    if (st) {
        st->watched = st->started = false;
        if (st->event == CHILD_TRACED) st->event = 0;
        if (st->attached) {
            st->program->debugger = NULL;
            unlink_child(debugger, st);
            extra = st;
            wait_queue_wake_all(&waiting_parents);      /* another thread may wait for it */
        }
    }
    lock_release(&process_lock);
    status_put(extra);                          /* the list's, */
    status_put(extra);                          /* and the program's */
}

/* With process_lock held, and released here. */
static void tell_debugger(struct child_status *st, int sig) {
    if (st == NULL) {
        lock_release(&process_lock);
        return;
    }
    st->event = CHILD_TRACED;
    st->stop_signal = sig;
    tell_parent(st, true);
}

void process_traced(struct thread *p, int sig) {
    lock_acquire(&process_lock);
    struct child_status *st = p->status;
    if (st && st->debugger) st = st->debugger;
    tell_debugger(st && st->watched ? st : NULL, sig);
}

void process_traced_id(struct thread *debugger, int id, int sig) {
    lock_acquire(&process_lock);
    tell_debugger(watched_record(debugger, id), sig);
}

int process_next_watched(struct thread *debugger, bool *started) {
    int id = 0;
    lock_acquire(&process_lock);
    for (const struct child_status *st = debugger->children; st && id == 0; st = st->next) {
        if (!st->watched || st->done) continue;
        id = st->id;
        *started = st->started;
    }
    lock_release(&process_lock);
    return id;
}

void process_forget_children(struct thread *t) {
    for (;;) {
        lock_acquire(&process_lock);
        struct child_status *st = t->children;
        int group = -1;
        if (st) unlink_child(t, st);
        /* Still running: an orphan now. Nobody waits for it, its end
           signals nobody, and its getppid is 0 (adopted by the kernel,
           which collects it, as init does on Unix). */
        if (st && !st->done && st->parent_id == t->id) {
            st->parent_id = 0;
            thread_orphan(st->id, t->id);       /* process_lock -> threads_lock */
            group = thread_pgid_of(st->id);
        }
        lock_release(&process_lock);
        if (group > 0 && group != t->group) thread_group_lost_parent(group, t->sid);
        if (st == NULL) return;
        status_put(st);
    }
}

/* ---- execve ------------------------------------------------------------------ */

/* What ps calls the program at `path`: its last name. Those of apps are all
   called app.elf (docs/apps.md): there it is the name of the app's folder. */
static const char *program_name(const char *path, char *folder, size_t size) {
    size_t last = 0, before = 0;                /* where the last two names start */
    for (size_t i = 0; path[i]; i++) {
        if (path[i] != '/') continue;
        before = last;
        last = i + 1;
    }
    if (strcmp(path + last, "app.elf") != 0 || last < before + 2) return path + last;
    size_t length = last - 1 - before;
    if (length > size - 1) length = size - 1;
    memcpy(folder, path + before, length);
    folder[length] = '\0';
    return folder;
}

int64_t process_execve(const char *given, struct program_args *args) {
    struct thread *me = thread_current();
    /* Only a program's first thread may run another program: it keeps the
       process's id (Linux lets any thread, which takes the first's id). */
    if (me->owner) return -EBUSY;
    char path[PATH_MAX];
    struct vfs_node file;
    struct program_app app;
    if (!path_resolve(me->cwd, given, path)) return -ENAMETOOLONG;
    if (!manifest_find_program(path, &file, &app)) return path_error(path);
    if (file.is_directory || !perm_may(&file, PERM_EXEC)) return -EACCES;
    /* POSIX: the other threads end first. Wait until they are freed:
       they use the address space that is about to go. */
    if (__atomic_load_n(&me->extra_threads, __ATOMIC_SEQ_CST) > 0) {
        thread_kill_members(me);
        while (__atomic_load_n(&me->extra_threads, __ATOMIC_SEQ_CST) > 0) {
            if (thread_interrupted()) return -EINTR;
            thread_sleep(1);
            thread_reap();
        }
        thread_reclaim_wait(me);                /* swap may have begun while there were several */
    }
    me->threads_ending = false;                 /* the new program may make threads */
    char folder[VFS_NAME_MAX] = { 0 };
    return user_exec(me, &file, &app, args, program_name(path, folder, sizeof(folder)));  /* returns only on failure */
}
