/* System calls that say how the CPUs are shared: scheduling classes and
   reservations (sched_setattr, sched_getattr), and a limit for a program. */
#include "caps.h"
#include "cpu.h"
#include "syscall_internal.h"
#include "syscall.h"
#include "user.h"
#include "usercopy.h"
#include "thread.h"

#define ATTR_FIRST_SIZE 32              /* struct sched_attr's first version */

/* sched_setattr(id, attr): thread `id`'s class (SCHED_...), nice value and
   reservation; 0 is the caller. */
int64_t sys_sched_setattr(struct interrupt_frame *f) {
    int id = ARG1 == 0 ? thread_current()->id : (int)ARG1;
    struct sched_attr a;
    int64_t error = copy_struct_from_user(&a, sizeof(a), ATTR_FIRST_SIZE, ARG2);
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
    struct sched_attr a;
    int result = thread_get_sched(id, &a);
    if (result) return result;
    return copy_struct_to_user(ARG2, &a, sizeof(a), ATTR_FIRST_SIZE);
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
