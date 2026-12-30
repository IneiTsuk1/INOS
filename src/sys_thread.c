/* System calls for threads in programs: thread_spawn, thread_exit,
   gettid, set_tls and futex. A program's threads share its process (the
   first thread's record: see struct thread in thread.h). The C library
   builds pthread_create, pthread_join and its mutexes on these. */
#include "syscall_internal.h"
#include "futex.h"
#include "heap.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "trace.h"
#include "user.h"

#define MSR_FS_BASE 0xC0000100

static void write_fs_base(uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(MSR_FS_BASE), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

/* The new thread's first moment: in the kernel, on its own stack, with
   the frame thread_spawn made. It leaves for user mode at its entry. */
static void member_entry(void *arg) {
    struct interrupt_frame frame = *(struct interrupt_frame *)arg;
    thread_current()->start_frame = NULL;
    kfree(arg);
    __asm__ volatile ("cli");
    thread_current()->user_frame = &frame;
    thread_check_limits();                      /* its program may be stopped */
    trace_leave(&frame, false);
    enter_user_frame(&frame);
}

/* thread_spawn(entry, stack, arg, tls, tid_address): a new thread in this
   program, starting at entry(arg) with its stack pointer at `stack` and
   its FS base at `tls`. If tid_address is not 0, the kernel writes the
   new thread's id there before it starts, and when the thread ends it
   writes 0 there and wakes the futex on it (pthread_join waits on it). */
int64_t sys_thread_spawn(struct interrupt_frame *f) {
    uint64_t entry = ARG1, stack = ARG2, arg = ARG3, tls = ARG4, tid_address = ARG5;
    if (entry >= USER_SPACE_END || stack >= USER_SPACE_END || stack < 4096 || tls >= USER_SPACE_END ||
        (tid_address & 3) || tid_address >= USER_SPACE_END) {
        return -EINVAL;
    }
    struct interrupt_frame *start = kmalloc(sizeof(*start));
    if (start == NULL) return -ENOMEM;
    /* The caller's frame, for its user-mode selectors and flags; then the
       new thread's own registers. */
    *start = *f;
    start->rip = entry;
    start->rsp = stack;
    start->rdi = arg;
    start->rax = 0;
    if (thread_current()->trace_step) start->rflags &= ~0x100ull;   /* a debugger steps us, not it */
    struct thread *t = thread_create_member(member_entry, start);
    if (t == NULL) {
        kfree(start);
        return -EAGAIN;
    }
    t->start_frame = start;
    t->fs_base = tls;
    t->clear_tid = tid_address;
    int32_t id = t->id;
    if (tid_address && !copy_to_user(tid_address, &id, sizeof(id))) {
        thread_discard(t);                      /* never ran: the idle thread frees it */
        return -EFAULT;
    }
    thread_resume(t);
    return id;
}

/* thread_exit(): end this thread only. The program's first thread waits
   for the others, then ends the program with 0, as POSIX says a process
   ends when its last thread does. */
int64_t sys_thread_exit(struct interrupt_frame *f) {
    (void)f;
    struct thread *me = thread_current();
    if (me->owner == NULL) {
        while (__atomic_load_n(&me->extra_threads, __ATOMIC_SEQ_CST) > 0) {
            if (thread_interrupted()) return -EINTR;    /* a handler runs, then it calls again */
            thread_sleep(5);
        }
        exit_program(0);
    }
    if (me->clear_tid) {
        uint32_t zero = 0;
        if (copy_to_user(me->clear_tid, &zero, sizeof(zero))) futex_wake(me->clear_tid, UINT64_MAX, true);
    }
    syscall_put_borrowed(me);
    thread_exit();
}

int64_t sys_gettid(struct interrupt_frame *f) {
    (void)f;
    return thread_current()->id;
}

/* set_tls(address): this thread's FS base (what %fs: addresses). */
int64_t sys_set_tls(struct interrupt_frame *f) {
    if (ARG1 >= USER_SPACE_END) return -EINVAL;
    struct thread *me = thread_current();
    uint64_t flags = interrupts_off();          /* no switch between the two */
    me->fs_base = ARG1;
    write_fs_base(ARG1);
    interrupts_restore(flags);
    return 0;
}

/* futex(address, op, value, timeout): FUTEX_WAIT sleeps while the word is
   `value` (timeout: a struct timespec, or 0 for none); FUTEX_WAKE wakes
   up to `value` threads. */
int64_t sys_futex(struct interrupt_frame *f) {
    uint64_t address = ARG1, op = ARG2 & ~(uint64_t)FUTEX_PRIVATE_FLAG;
    bool own = ARG2 & FUTEX_PRIVATE_FLAG;
    if (address >= USER_SPACE_END) return -EFAULT;
    if (op == FUTEX_WAKE) return futex_wake(address, ARG3, own);
    if (op != FUTEX_WAIT) return -ENOSYS;
    uint64_t ns = 0;
    if (ARG4) {
        struct timespec ts;
        if (!copy_from_user(&ts, ARG4, sizeof(ts))) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) return -EINVAL;
        if (ts.tv_sec > 1000000000) ts.tv_sec = 1000000000;
        ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        if (ns == 0) ns = 1;                    /* a zero timeout: look, and time out at once */
    }
    int64_t result = futex_wait(address, (uint32_t)ARG3, ns, own);
    return result == -EINTR && ns ? -EINTR_TIMED : result;
}
