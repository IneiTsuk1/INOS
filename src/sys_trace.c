/* ptrace: how a debugger looks into another program and controls it. What
   happens in the watched program itself is in trace.c. */
#include "syscall_internal.h"
#include "caps.h"
#include "heap.h"
#include "memory.h"
#include "mmap.h"
#include "process.h"
#include "signal.h"
#include "string.h"
#include "thread.h"
#include "trace.h"
#include "user.h"

#define INT3 0xCC

/* ---- Who may watch whom ---------------------------------------------------- */

/* All that p can do, or could after it changed its user back. */
static uint32_t reach_of(const struct thread *p) {
    return caps_of(p) | (p->uid == 0 ? caps_as(p, 0) : 0) | (p->caps_kept & caps_limit_of(p));
}

/* Whoever controls a program has all of its rights. So a debugger must have them
   already: the same user, or root with all its power; no right given up that the
   other still has; and an app may not act as another app. */
static bool may_watch(const struct thread *d, const struct thread *p) {
    if (reach_of(p) & ~caps_of(d)) return false;
    if (d->denied & ~p->denied) return false;
    if (d->app[0] && strcmp(d->app, p->app) != 0) return false;
    if (caps_of(d) == CAP_ALL) return true;
    return p->uid == d->euid && p->euid == d->euid && p->gid == d->egid && p->egid == d->egid;
}

struct watch {
    struct thread *debugger;        /* itself, in ATTACH: it is running */
    struct thread *p;               /* the other, in TRACEME */
    struct trace *trace;            /* one for the program, if it has none */
};

/* With all threads locked: d watches p from now on. */
static int64_t begin_watch(struct thread *d, struct thread *p, struct watch *w, bool started) {
    if (p == d || p->owner || p->address_space == 0 || p->state == THREAD_NEW) return -EPERM;
    if (d->traces_no_more || !may_watch(d, p) || trace_active(p)) return -EPERM;
    /* The other end of p's first use of the lock on its memory map: see
       thread_is_still, and vm_enter. */
    if (p->trace == NULL) {
        __atomic_store_n(&p->trace, w->trace, __ATOMIC_SEQ_CST);
        w->trace = NULL;
    }
    d->traces = true;
    p->trace->started = started;
    p->trace->only = 0;
    __atomic_store_n(&p->trace->debugger, d->id, __ATOMIC_SEQ_CST);
    return 0;
}

static int64_t parent_watches(struct thread *parent, void *arg) {
    struct watch *w = arg;
    if (parent->address_space == 0) return -EPERM;
    return begin_watch(parent, w->p, w, true);
}

static int64_t watch_this(struct thread *t, void *arg) {
    struct watch *w = arg;
    int64_t error = begin_watch(w->debugger, t, w, false);
    if (error) return error;
    t->trace->event = (struct ptrace_event){ sizeof(struct ptrace_event), PTRACE_EVENT_STOP, t->id, SIGSTOP, 0 };
    __atomic_store_n(&t->trace->stopped, true, __ATOMIC_SEQ_CST);
    thread_members_poke(t);
    return 0;
}

static int64_t begin(struct thread *me, int id) {
    struct watch w = { me, me, kmalloc(sizeof(struct trace)) };
    if (w.trace == NULL) return -ENOMEM;
    memset(w.trace, 0, sizeof(*w.trace));
    int64_t error;
    if (id == 0) {
        /* A parent of 0 is the kernel's shell, or none. */
        error = me->parent_id > 0 ? process_watch_me(me) : -EPERM;
        if (error == 0) {
            error = thread_with(me->parent_id, parent_watches, &w);
            if (error) process_unwatch_me(me);
        }
    } else if (!thread_may_act_on(id)) {
        error = -EPERM;
    } else {
        error = process_watch(me, id);          /* its events come to our waitpid */
        if (error == 0) {
            error = thread_with(id, watch_this, &w);
            if (error) process_unwatch(me, id);
            else process_traced_id(me, id, SIGSTOP);
        }
    }
    kfree(w.trace);
    return error;
}

/* ---- The program that the caller watches ------------------------------------ */

struct look {
    struct thread *debugger;
    int program;                    /* the id of its first thread */
    int signal;
    struct ptrace_event event;
    struct ptrace_regs *regs;
    uint64_t rip;
    int *ids;
    uint64_t count, room;
};

/* With all threads locked: is t of a program that we watch? */
static bool watched(const struct thread *t, const struct look *l) {
    const struct thread *p = t->owner ? t->owner : t;
    return trace_active(p) && p->trace->debugger == l->debugger->id;
}

static int64_t look_still(struct thread *t, void *arg) {
    struct look *l = arg;
    if (!watched(t, l)) return -ESRCH;
    struct thread *p = thread_process(t);
    if (!p->trace->stopped || p->trace->only) return -EBUSY;
    l->program = p->id;
    l->event = p->trace->event;
    for (struct thread *m = p; m; m = thread_next_member(p, m)) if (!thread_is_still(m)) return -EAGAIN;
    return 0;
}

/* Is the program stopped, and do all its threads stand still? They do within a
   moment: each stops on its way back to user mode. */
static int64_t wait_still(struct look *l, int id, bool must_be) {
    for (;;) {
        int64_t error = thread_with(id, look_still, l);
        if (error != -EAGAIN) return error;
        if (!must_be && thread_interrupted()) return -EINTR;
        thread_sleep(1);
    }
}

/* Its memory, for us alone (thread_reclaim_end gives it back). NULL if it is
   gone. Whoever has it now has it for a moment. */
static struct thread *take_memory(int program) {
    for (;;) {
        bool gone;
        struct thread *p = thread_take_memory(program, &gone);
        if (p || gone) return p;
        thread_sleep(1);
    }
}

/* ---- Breakpoints ------------------------------------------------------------ */

/* All with the program's memory taken. */

static struct trace_break *find_break(struct trace *tr, uint64_t address) {
    for (int i = 0; i < tr->break_count; i++) if (tr->breaks[i].address == address) return &tr->breaks[i];
    return NULL;
}

static bool put_byte(struct thread *p, uint64_t address, uint8_t byte) {
    return vm_look(p, address, &byte, 1, true) == 1;
}

/* The breakpoint that was out for a step goes back in. */
static void put_back(struct thread *p) {
    if (p->trace->lifted) put_byte(p, p->trace->lifted, INT3);
    p->trace->lifted = 0;
}

static void remove_breaks(struct thread *p) {
    struct trace *tr = p->trace;
    for (int i = 0; i < tr->break_count; i++) {
        if (tr->breaks[i].address != tr->lifted) put_byte(p, tr->breaks[i].address, tr->breaks[i].byte);
    }
    tr->break_count = 0;
    tr->lifted = 0;
}

static int64_t add_break(struct thread *p, uint64_t address) {
    struct trace *tr = p->trace;
    if (find_break(tr, address)) return -EEXIST;
    if (tr->break_count == PTRACE_BREAKS_MAX) return -ENOSPC;
    struct trace_break b = { address, 0 };
    if (vm_look(p, address, &b.byte, 1, false) != 1 || !put_byte(p, address, INT3)) return -EFAULT;
    tr->breaks[tr->break_count++] = b;
    return 0;
}

static int64_t remove_break(struct thread *p, uint64_t address) {
    struct trace *tr = p->trace;
    struct trace_break *b = find_break(tr, address);
    if (b == NULL) return -ENOENT;
    if (tr->lifted == address) tr->lifted = 0;
    else put_byte(p, address, b->byte);
    *b = tr->breaks[--tr->break_count];
    return 0;
}

/* What the program would see, without our int3s; or change it under them. */
static uint64_t copy_part(struct thread *p, uint64_t address, uint8_t *data, uint64_t length, bool write) {
    struct trace *tr = p->trace;
    uint64_t done = 0;
    if (!write) {
        done = vm_look(p, address, data, length, false);
        for (int i = 0; i < tr->break_count; i++) {
            uint64_t at = tr->breaks[i].address - address;      /* huge if it is before it */
            if (at < done) data[at] = tr->breaks[i].byte;
        }
        return done;
    }
    while (done < length) {
        struct trace_break *b = NULL;
        uint64_t until = length;                /* up to the next breakpoint */
        for (int i = 0; i < tr->break_count; i++) {
            uint64_t at = tr->breaks[i].address - address;
            if (at >= done && at < until) {
                until = at;
                b = &tr->breaks[i];
            }
        }
        done += vm_look(p, address + done, data + done, until - done, true);
        if (done < until) break;
        if (b && b->address == tr->lifted) {
            if (!put_byte(p, b->address, data[done])) break;
        }
        if (b) b->byte = data[done++];
    }
    return done;
}

/* READ and WRITE: a page at a time, through a buffer of ours. */
static int64_t copy(struct look *l, uint64_t address, uint64_t ours, uint64_t length, bool write) {
    if (length == 0) return 0;
    if (length > 0x7FFFFFFF) length = 0x7FFFFFFF;
    uint8_t *buffer = kmalloc(PAGE_SIZE);
    if (buffer == NULL) return -ENOMEM;
    uint64_t done = 0;
    int64_t error = 0;
    while (done < length && !error) {
        uint64_t part = length - done < PAGE_SIZE ? length - done : PAGE_SIZE;
        if (write && !copy_from_user(buffer, ours + done, part)) {
            error = -EFAULT;
            break;
        }
        struct thread *p = take_memory(l->program);
        if (p == NULL) {
            error = -ESRCH;
            break;
        }
        uint64_t copied = copy_part(p, address + done, buffer, part, write);
        thread_reclaim_end(p);
        if (!write && !copy_to_user(ours + done, buffer, copied)) error = -EFAULT;
        else done += copied;
        if (copied < part) break;
    }
    kfree(buffer);
    if (done > 0) return (int64_t)done;
    return error ? error : -EFAULT;
}

static int64_t describe(struct look *l, uint64_t address, uint64_t to) {
    struct ptrace_map m;
    struct thread *p = take_memory(l->program);
    if (p == NULL) return -ESRCH;
    memset(&m, 0, sizeof(m));
    bool found = vm_describe(p, address, &m);
    thread_reclaim_end(p);
    return found ? copy_struct_to_user(to, &m, sizeof(m), sizeof(m)) : -ENOENT;
}

/* ---- Registers -------------------------------------------------------------- */

/* As in signal.c: what a program may change of RFLAGS by itself. */
#define USER_FLAGS 0x40CD5ull
#define FLAG_IF    0x200ull
#define FLAG_TF    0x100ull

static int64_t get_regs(struct thread *t, void *arg) {
    struct look *l = arg;
    if (!watched(t, l)) return -ESRCH;
    const struct interrupt_frame *f = t->user_frame;
    if (f == NULL || t->state == THREAD_NEW) return -EBUSY;     /* it has not run yet */
    *l->regs = (struct ptrace_regs){
        .size = l->regs->size, .call = t->in_syscall > 0 && f->vector == 0x80 ? (int32_t)f->rax : -1,
        .rax = f->rax, .rbx = f->rbx, .rcx = f->rcx, .rdx = f->rdx, .rsi = f->rsi, .rdi = f->rdi,
        .rbp = f->rbp, .rsp = f->rsp, .r8 = f->r8, .r9 = f->r9, .r10 = f->r10, .r11 = f->r11,
        .r12 = f->r12, .r13 = f->r13, .r14 = f->r14, .r15 = f->r15,
        .rip = f->rip, .rflags = f->rflags & ~FLAG_TF, .fs_base = t->fs_base,
    };
    return 0;
}

static int64_t set_regs(struct thread *t, void *arg) {
    struct look *l = arg;
    if (!watched(t, l)) return -ESRCH;
    struct interrupt_frame *f = t->user_frame;
    const struct ptrace_regs *r = l->regs;
    if (f == NULL || !t->halted) return -EBUSY;
    if (r->rip >= USER_SPACE_END || r->rsp >= USER_SPACE_END) return -EINVAL;
    f->rax = r->rax; f->rbx = r->rbx; f->rcx = r->rcx; f->rdx = r->rdx; f->rsi = r->rsi; f->rdi = r->rdi;
    f->rbp = r->rbp; f->rsp = r->rsp; f->r8 = r->r8; f->r9 = r->r9; f->r10 = r->r10; f->r11 = r->r11;
    f->r12 = r->r12; f->r13 = r->r13; f->r14 = r->r14; f->r15 = r->r15;
    f->rip = r->rip;
    f->rflags = (r->rflags & USER_FLAGS) | FLAG_IF | 0x2;
    t->frame_changed = true;                    /* rcx and r11 too, which sysret loses */
    return 0;
}

static int64_t list_threads(struct thread *t, void *arg) {
    struct look *l = arg;
    if (!watched(t, l)) return -ESRCH;
    struct thread *p = thread_process(t);
    for (struct thread *m = p; m; m = thread_next_member(p, m)) {
        if (m->state == THREAD_DEAD || m->state == THREAD_NEW) continue;
        if (l->count < l->room) l->ids[l->count] = m->id;
        l->count++;
    }
    return 0;
}

/* ---- Going on ---------------------------------------------------------------- */

/* Give the signal to the thread that the event was about. */
static void pass(struct thread *p, int signal) {
    for (struct thread *m = p; m; m = thread_next_member(p, m)) {
        m->trace_step = false;
        if (m->id == p->trace->event.thread) m->trace_signal = signal;
    }
}

static int64_t go_all(struct thread *t, void *arg) {
    struct look *l = arg;
    if (!watched(t, l)) return -ESRCH;
    struct thread *p = thread_process(t);
    pass(p, l->signal);
    p->trace->only = 0;
    __atomic_store_n(&p->trace->stopped, false, __ATOMIC_SEQ_CST);
    thread_members_go(p);
    return 0;
}

static int64_t go_one(struct thread *t, void *arg) {
    struct look *l = arg;
    if (!watched(t, l)) return -ESRCH;
    struct thread *p = thread_process(t);
    pass(p, l->signal);
    t->trace_step = true;
    p->trace->only = t->id;
    thread_members_go(p);
    return 0;
}

static int64_t let_go(struct thread *t, void *arg) {
    int64_t error = go_all(t, arg);
    if (!error) __atomic_store_n(&thread_process(t)->trace->debugger, 0, __ATOMIC_SEQ_CST);
    return error;
}

static int64_t rip_of(struct thread *t, void *arg) {
    struct look *l = arg;
    if (!watched(t, l)) return -ESRCH;
    l->rip = t->user_frame ? t->user_frame->rip : 0;
    return 0;
}

static int64_t step(struct look *l, int id) {
    int64_t error = thread_with(id, rip_of, l);
    if (error) return error;
    struct thread *p = take_memory(l->program);
    if (p == NULL) return -ESRCH;
    put_back(p);
    const struct trace_break *b = find_break(p->trace, l->rip);
    if (b && put_byte(p, b->address, b->byte)) p->trace->lifted = b->address;
    thread_reclaim_end(p);
    return thread_with(id, go_one, l);
}

static int64_t go_on(struct look *l) {
    struct thread *p = take_memory(l->program);
    if (p == NULL) return -ESRCH;
    put_back(p);
    thread_reclaim_end(p);
    return thread_with(l->program, go_all, l);
}

static int64_t detach(struct look *l) {
    struct thread *p = take_memory(l->program);
    if (p == NULL) return -ESRCH;
    remove_breaks(p);
    thread_reclaim_end(p);
    process_unwatch(l->debugger, l->program);
    return thread_with(l->program, let_go, l);
}

/* Stop it, unless it is. 1: it stops now, and the debugger is to be told. */
static int64_t stop_now(struct thread *t, void *arg) {
    struct look *l = arg;
    if (!watched(t, l)) return -ESRCH;
    struct thread *p = thread_process(t);
    l->program = p->id;
    if (p->trace->stopped && p->trace->only == 0) return 0;
    p->trace->event = (struct ptrace_event){ sizeof(struct ptrace_event), PTRACE_EVENT_STOP, p->id, SIGSTOP, 0 };
    p->trace->only = 0;
    __atomic_store_n(&p->trace->stopped, true, __ATOMIC_SEQ_CST);
    thread_members_poke(p);
    return 1;
}

/* No program more, for a thread that ends: a child may be asking for it now. */
static int64_t watch_no_more(struct thread *t, void *arg) {
    (void)arg;
    t->traces_no_more = true;
    return t->traces;
}

void trace_debugger_ends(struct thread *me) {
    if (thread_with(me->id, watch_no_more, NULL) != 1) return;
    int id;
    bool started;
    while ((id = process_next_watched(me, &started)) > 0) {
        struct look l = { .debugger = me };
        if (started) {
            process_unwatch(me, id);
            thread_kill(id);
            continue;
        }
        /* It goes on without us, and without our breakpoints. */
        if (thread_with(id, stop_now, &l) < 0 || wait_still(&l, id, true) != 0 || detach(&l) != 0) {
            process_unwatch(me, id);            /* it has ended */
        }
    }
}

/* ---- The call --------------------------------------------------------------- */

static int64_t give_threads(struct look *l, int id, uint64_t to, uint64_t room) {
    if (room > 4096) room = 4096;
    l->room = room;
    l->ids = kmalloc((room ? room : 1) * sizeof(int));
    if (l->ids == NULL) return -ENOMEM;
    int64_t error = thread_with(id, list_threads, l);
    uint64_t have = l->count < room ? l->count : room;
    if (!error && have && !copy_to_user(to, l->ids, have * sizeof(int))) error = -EFAULT;
    kfree(l->ids);
    return error ? error : (int64_t)l->count;
}

/* ptrace(request, id, address, data, length): see abi.h. */
int64_t sys_ptrace(struct interrupt_frame *f) {
    struct thread *me = process_current();
    if (ARG1 == PTRACE_TRACEME) return begin(me, 0);
    if (ARG2 == 0 || ARG2 > 0x7FFFFFFF) return -ESRCH;
    int id = (int)ARG2;
    if (ARG1 == PTRACE_ATTACH) return begin(me, id);

    struct look l = { .debugger = me };
    if (ARG1 == PTRACE_INTERRUPT) {
        int64_t result = thread_with(id, stop_now, &l);
        if (result == 1) process_traced_id(me, l.program, SIGSTOP);
        return result < 0 ? result : 0;
    }
    int64_t error = wait_still(&l, id, false);
    if (error) return error;

    struct ptrace_regs regs;
    switch (ARG1) {
    case PTRACE_CONT: case PTRACE_SINGLESTEP: case PTRACE_DETACH:
        if (ARG4 >= NSIG) return -EINVAL;
        l.signal = (int)ARG4;
        return ARG1 == PTRACE_CONT ? go_on(&l) : ARG1 == PTRACE_DETACH ? detach(&l) : step(&l, id);
    case PTRACE_GETREGS:
        l.regs = &regs;
        memset(&regs, 0, sizeof(regs));
        error = thread_with(id, get_regs, &l);
        return error ? error : copy_struct_to_user(ARG4, &regs, sizeof(regs), sizeof(regs));
    case PTRACE_SETREGS:
        l.regs = &regs;
        error = copy_struct_from_user(&regs, sizeof(regs), sizeof(regs), ARG4);
        return error ? error : thread_with(id, set_regs, &l);
    case PTRACE_READ: case PTRACE_WRITE:
        return copy(&l, ARG3, ARG4, ARG5, ARG1 == PTRACE_WRITE);
    case PTRACE_BREAK: case PTRACE_UNBREAK: {
        struct thread *p = take_memory(l.program);
        if (p == NULL) return -ESRCH;
        error = ARG1 == PTRACE_BREAK ? add_break(p, ARG3) : remove_break(p, ARG3);
        thread_reclaim_end(p);
        return error;
    }
    case PTRACE_EVENT:
        return copy_struct_to_user(ARG4, &l.event, sizeof(l.event), sizeof(l.event));
    case PTRACE_MAP:
        return describe(&l, ARG3, ARG4);
    case PTRACE_THREADS:
        return give_threads(&l, id, ARG4, ARG5);
    default:
        return -EINVAL;
    }
}
