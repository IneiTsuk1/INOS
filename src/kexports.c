/* What kernel modules may use of the kernel. A module that needs more adds a
   line here. Everything else stays private, also from a signed module, so
   that it can change without breaking one. */
#include "module.h"
#include "devfs.h"
#include "dma.h"
#include "driver.h"
#include "heap.h"
#include "log.h"
#include "mutex.h"
#include "print.h"
#include "random.h"
#include "string.h"
#include "thread.h"
#include "timer.h"

/* The table holds distances instead of addresses. So it needs no fixing up when
   Limine moves the kernel, and stays in read-only memory (linker.ld). */
struct kexport {
    int32_t symbol, name;               /* from this field itself to what it means */
};

#define EXPORT(symbol)                                              \
    __asm__(".pushsection .rodata.kexport_names, \"a\"\n"           \
            "kexport_name_" #symbol ": .asciz \"" #symbol "\"\n"    \
            ".popsection\n"                                         \
            ".pushsection .kexports, \"a\"\n"                       \
            ".balign 4\n"                                           \
            ".long " #symbol " - .\n"                               \
            ".long kexport_name_" #symbol " - .\n"                  \
            ".popsection\n")

/* The compiler calls these by itself. */
EXPORT(memcpy);
EXPORT(memmove);
EXPORT(memset);
EXPORT(memcmp);
EXPORT(__stack_chk_fail);

EXPORT(strlen);
EXPORT(strcmp);
EXPORT(strncmp);
EXPORT(kprintf);
EXPORT(klog);
EXPORT(kmalloc);
EXPORT(kfree);
EXPORT(mutex_lock);
EXPORT(mutex_trylock);
EXPORT(mutex_unlock);
EXPORT(smp_call_poll);                  /* lock.h's spinlocks */
EXPORT(thread_sleep);
EXPORT(thread_yield);
EXPORT(timer_ticks);
EXPORT(random_u64);
EXPORT(devfs_add);
EXPORT(devfs_remove);

/* For drivers (docs/drivers.md). */
EXPORT(driver_register);
EXPORT(driver_unregister);
EXPORT(device_map_bar);
EXPORT(device_enable);
EXPORT(device_interrupts);
EXPORT(device_interrupts_off);
EXPORT(device_quiet);
EXPORT(dma_alloc);
EXPORT(dma_free);
EXPORT(guard_strike);
EXPORT(guard_is_cut);

extern const struct kexport kexports_start[], kexports_end[];       /* linker.ld */

static uint64_t follow(const int32_t *distance) {
    return (uint64_t)distance + (uint64_t)(int64_t)*distance;
}

uint64_t kexport_find(const char *name) {
    for (const struct kexport *e = kexports_start; e < kexports_end; e++) {
        if (strcmp((const char *)follow(&e->name), name) == 0) return follow(&e->symbol);
    }
    return 0;
}
