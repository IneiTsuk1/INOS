/* System calls that say how the CPUs are shared: scheduling classes and
   reservations (sched_setattr, sched_getattr), and a limit for a program. */
#include "caps.h"
#include "cpu.h"
#include "syscall_internal.h"
#include "syscall.h"
#include "user.h"
#include "thread.h"

/* A struct that may grow in later versions starts with its size, as the
   caller knows it. What a shorter one does not have is 0; what a longer
   one has and we do not know must be 0. The size is read once: another
   thread of the program may change it meanwhile. */
#define ATTR_FIRST_SIZE 32              /* struct sched_attr's first version */
#define ATTR_MOST       4096

_Static_assert(sizeof(struct sched_attr) == ATTR_FIRST_SIZE, "struct sched_attr's size is ABI");

static int64_t attr_size(uint64_t address, uint32_t *size) {
    if (!copy_from_user(size, address, sizeof(*size))) return -EFAULT;
    if (*size < ATTR_FIRST_SIZE) return -EINVAL;
    return *size > ATTR_MOST ? -E2BIG : 0;
}

static int64_t copy_attr(struct sched_attr *a, uint64_t address) {
    uint32_t size;
    int64_t error = attr_size(address, &size);
    if (error) return error;
    if (!copy_from_user(a, address, sizeof(*a))) return -EFAULT;
    a->size = sizeof(*a);
    for (uint32_t at = sizeof(*a); at < size; at++) {
        uint8_t byte;
        if (!copy_from_user(&byte, address + at, 1)) return -EFAULT;
        if (byte) return -E2BIG;
    }
    return 0;
}

/* sched_setattr(id, attr): thread `id`'s class (SCHED_...), nice value and
   reservation; 0 is the caller. */
int64_t sys_sched_setattr(struct interrupt_frame *f) {
    int id = ARG1 == 0 ? thread_current()->id : (int)ARG1;
    struct sched_attr a;
    int64_t error = copy_attr(&a, ARG2);
    if (error) return error;
    if (a.reserved != 0) return -EINVAL;
    if (!thread_may_act_on(id)) return -EPERM;
    /* What takes the CPU from others is not everyone's to give. */
    if ((a.policy == SCHED_DEADLINE || a.nice < 0) && !caps_have(CAP_RESOURCES)) return -EPERM;
    return thread_set_sched(id, &a);
}

/* sched_getattr(id, attr): the same, as it is now. attr->size says how much
   fits. */
int64_t sys_sched_getattr(struct interrupt_frame *f) {
    int id = ARG1 == 0 ? thread_current()->id : (int)ARG1;
    uint32_t size;
    int64_t error = attr_size(ARG2, &size);
    if (error) return error;
    struct sched_attr a;
    int result = thread_get_sched(id, &a);
    if (result) return result;
    return copy_to_user(ARG2, &a, sizeof(a)) ? 0 : -EFAULT;
}

/* cpu_limit(pid, percent): from now on program `pid` (0: the caller) gets at
   most `percent` of one CPU for all its threads together; 0: no limit, -1:
   leave it. Returns the limit it had. */
int64_t sys_cpu_limit(struct interrupt_frame *f) {
    int id = ARG1 == 0 ? process_current()->id : (int)ARG1;
    int64_t percent = (int64_t)ARG2;
    if (percent < -1 || percent > 100 * MAX_CPUS) return -EINVAL;
    if (!thread_may_act_on(id)) return -EPERM;
    return thread_cpu_limit(id, (int)percent, caps_have(CAP_RESOURCES));
}
