/* System calls for a program's memory. mmap.c does the work. */
#include "syscall_internal.h"
#include "mmap.h"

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
