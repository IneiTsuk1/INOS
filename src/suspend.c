#include "suspend.h"
#include "cpupower.h"
#include "gfx.h"
#include "inos/errno.h"
#include "log.h"
#include "storage.h"
#include "thread.h"
#include "tsc.h"

#define FREEZE_MS 5000          /* how long the programs may take to stand still */
#define PATIENT_MS 2000         /* so long also for those that wait for a disk */

static volatile bool active;
static struct thread *sleeper;              /* who called suspend: set before `active` */
static const char *volatile woken_by;       /* NULL: nobody yet */

bool suspend_active(void) {
    return __atomic_load_n(&active, __ATOMIC_ACQUIRE);
}

bool suspend_input(const char *what) {
    if (!suspend_active()) return false;
    const char *nobody = NULL;
    if (__atomic_compare_exchange_n(&woken_by, &nobody, what, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        thread_unblock(sleeper);
    }
    return true;
}

static bool woken(void) {
    return __atomic_load_n(&woken_by, __ATOMIC_ACQUIRE) != NULL;
}

/* Every program stands still. False if one does not, or somebody woke us. */
static bool freeze(void) {
    threads_freeze(true);
    for (int waited = 0; waited < FREEZE_MS && !woken(); waited += 10) {
        if (threads_frozen(waited < PATIENT_MS)) return true;
        thread_sleep(10);
    }
    return false;
}

static void sleep_until_woken(uint64_t ms) {
    uint64_t end = ms ? tsc_now() + ms * tsc_per_ms : 0;
    while (!woken()) {
        if (end == 0) {
            thread_block();
            continue;
        }
        uint64_t now = tsc_now();
        if (now >= end) break;
        thread_block_timeout(tsc_to_us(end - now) * 1000 + 1000);
    }
}

int suspend(uint64_t ms) {
    static volatile bool taken;
    if (__atomic_exchange_n(&taken, true, __ATOMIC_ACQUIRE)) return -EBUSY;
    sleeper = thread_current();
    __atomic_store_n(&woken_by, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&active, true, __ATOMIC_RELEASE);
    int result = 0;
    uint64_t start = tsc_now(), asleep = start, awake = start;     /* `start`: getting ready, which may take long */
    if (freeze()) {
        storage_sync();                         /* what they wrote until now */
        gfx_dark(true);
        cpupower_sleep(true);
        idle_deep(true);
        asleep = tsc_now();
        sleep_until_woken(ms);
        awake = tsc_now();
        idle_deep(false);
        cpupower_sleep(false);
        gfx_dark(false);
    } else if (!woken()) {
        result = -EBUSY;
    }
    __atomic_store_n(&active, false, __ATOMIC_RELEASE);
    threads_freeze(false);
    const char *by = __atomic_load_n(&woken_by, __ATOMIC_ACQUIRE);
    __atomic_store_n(&taken, false, __ATOMIC_RELEASE);
    uint64_t ready = tsc_to_us(asleep - start) / 1000;
    if (result == 0 && ready >= 1000) klog(LOG_INFO, "power", "It took %lu ms to stop the programs and write the disks.", ready);
    if (result) klog(LOG_WARNING, "power", "Not asleep: a program could not be stopped.");
    else klog(LOG_INFO, "power", "Slept for %lu seconds, until %s.", tsc_to_us(awake - asleep) / 1000000,
              by ? by : "the time was up");
    return result;
}
