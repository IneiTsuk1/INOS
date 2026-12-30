/* System calls for time and the system: clocks, sleeping, uname,
   sysinfo, getrandom and reboot. */
#include "syscall_internal.h"
#include "caps.h"
#include "power.h"
#include "cpu.h"
#include "gfx.h"
#include "io.h"
#include "pmm.h"
#include "random.h"
#include "rtc.h"
#include "string.h"
#include "suspend.h"
#include "syscall.h"
#include "thread.h"
#include "perm.h"
#include "timer.h"
#include "tsc.h"
#include "lock.h"
#include "vdata.h"

#define NS_PER_SEC 1000000000ll

/* Nanoseconds since the TSC started, without 128-bit arithmetic: whole
   milliseconds, then the rest. */
static int64_t monotonic_ns(void) {
    uint64_t tsc = tsc_now();
    if (tsc_per_ms == 0) return (int64_t)timer_ticks() * 10000000ll;
    return (int64_t)((tsc / tsc_per_ms) * 1000000ull + (tsc % tsc_per_ms) * 1000000ull / tsc_per_ms);
}

/* The real time: the CMOS clock's second, read once, plus the TSC since.
   The offset is the time page's (vdata.c), so programs that read the
   clock there see the same time. */
static int64_t realtime_ns(void) {
    static int64_t offset;          /* realtime - monotonic, set at the first call */
    static bool known;
    if (!known) {
        if (!vdata_realtime_offset(&offset)) offset = (int64_t)rtc_now() * NS_PER_SEC - monotonic_ns();
        known = true;
    }
    return offset + monotonic_ns();
}

static int64_t cpu_time_ns(void) {
    struct thread *t = thread_current();
    uint64_t flags = interrupts_off();
    uint64_t tsc = t->run_tsc + (tsc_now() - cpu_current()->switch_tsc);
    interrupts_restore(flags);
    return tsc_per_ms ? (int64_t)(tsc / tsc_per_ms * 1000000ull + tsc % tsc_per_ms * 1000000ull / tsc_per_ms) : 0;
}

static int64_t clock_ns(uint64_t clock, int64_t *out) {
    switch (clock) {
    case CLOCK_REALTIME:  *out = realtime_ns(); return 0;
    case CLOCK_MONOTONIC: *out = monotonic_ns(); return 0;
    case CLOCK_PROCESS_CPUTIME_ID:              /* a process is one thread here */
    case CLOCK_THREAD_CPUTIME_ID: *out = cpu_time_ns(); return 0;
    }
    return -EINVAL;
}

int64_t sys_clock_gettime(struct interrupt_frame *f) {
    int64_t ns;
    int64_t error = clock_ns(ARG1, &ns);
    if (error) return error;
    struct timespec ts = { ns / NS_PER_SEC, ns % NS_PER_SEC };
    return copy_to_user(ARG2, &ts, sizeof(ts)) ? 0 : -EFAULT;
}

int64_t sys_clock_getres(struct interrupt_frame *f) {
    int64_t ns;
    int64_t error = clock_ns(ARG1, &ns);
    if (error) return error;
    if (ARG2 == 0) return 0;
    /* A clock reads to one TSC tick (sleeps wake on time too, by the
       local APIC timer, give or take an interrupt's latency). */
    int64_t res = tsc_per_ms ? (int64_t)(1000000 / tsc_per_ms) : 10000000;
    struct timespec ts = { 0, res > 0 ? res : 1 };
    return copy_to_user(ARG2, &ts, sizeof(ts)) ? 0 : -EFAULT;
}

int64_t sys_gettimeofday(struct interrupt_frame *f) {
    if (ARG1 == 0) return 0;                    /* the time zone (ARG2) is always UTC */
    int64_t ns = realtime_ns();
    struct timeval tv = { ns / NS_PER_SEC, (ns % NS_PER_SEC) / 1000 };
    return copy_to_user(ARG1, &tv, sizeof(tv)) ? 0 : -EFAULT;
}

/* Sleep `ns` nanoseconds: at least that long, as POSIX says, and not much
   more (the CPU's timer is armed for that moment). A signal's handler ends it:
   -EINTR, with what was left in *rem. A program that was only stopped (Ctrl+Z)
   makes the call again as it goes on, and sleeps until the time that it first
   had in mind (sleep_until). */
static int64_t sleep_ns(int64_t ns, uint64_t rem_address) {
    struct thread *me = thread_current();
    uint64_t now = tsc_now();
    uint64_t until = me->sleep_until ? me->sleep_until : now + (ns > 0 ? ns_to_tsc((uint64_t)ns) : 0);
    me->sleep_until = 0;
    int64_t result = 0;
    while (now < until && result == 0) {
        me->interruptible = true;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);        /* pairs with thread_kill's check */
        if (!thread_interrupted()) thread_block_timeout(tsc_to_ns(until - now));
        me->interruptible = false;
        now = tsc_now();
        if (now < until && thread_interrupted()) {
            me->sleep_until = until;
            result = -EINTR;
        }
    }
    if (rem_address) {
        uint64_t left = result ? tsc_to_ns(until - now) : 0;
        struct timespec rem = { (int64_t)(left / NS_PER_SEC), (int64_t)(left % NS_PER_SEC) };
        if (!copy_to_user(rem_address, &rem, sizeof(rem))) return -EFAULT;
    }
    return result;
}

static int64_t read_timespec(uint64_t address, int64_t *ns) {
    struct timespec ts;
    if (!copy_from_user(&ts, address, sizeof(ts))) return -EFAULT;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= NS_PER_SEC) return -EINVAL;
    if (ts.tv_sec > 1000000000) ts.tv_sec = 1000000000;      /* no overflow below */
    *ns = ts.tv_sec * NS_PER_SEC + ts.tv_nsec;
    return 0;
}

int64_t sys_nanosleep(struct interrupt_frame *f) {
    int64_t ns;
    int64_t error = read_timespec(ARG1, &ns);
    return error ? error : sleep_ns(ns, ARG2);
}

int64_t sys_clock_nanosleep(struct interrupt_frame *f) {
    int64_t ns, now;
    int64_t error = clock_ns(ARG1, &now);
    if (!error) error = read_timespec(ARG3, &ns);
    if (error) return error;
    if (ARG2 & TIMER_ABSTIME) return sleep_ns(ns - now, 0);
    return sleep_ns(ns, ARG4);
}

int64_t sys_uname(struct interrupt_frame *f) {
    struct utsname u;
    memset(&u, 0, sizeof(u));
    memcpy(u.sysname, "inos", 5);
    memcpy(u.nodename, "inos", 5);
    memcpy(u.release, "0.6", 4);
    memcpy(u.version, "POSIX-style syscalls, " __DATE__, sizeof("POSIX-style syscalls, " __DATE__));
    memcpy(u.machine, "x86_64", 7);
    return copy_to_user(ARG1, &u, sizeof(u)) ? 0 : -EFAULT;
}

int64_t sys_sysinfo(struct interrupt_frame *f) {
    struct sysinfo info;
    struct pmm_stats st;
    memset(&info, 0, sizeof(info));
    pmm_get_stats(&st);
    info.uptime = (int64_t)(timer_ticks() / 100);
    info.totalram = (st.total_frames - st.reserved_frames) * 4096;
    info.freeram = st.free_frames * 4096;
    info.procs = (uint64_t)threads_alive();
    info.mem_unit = 1;
    info.cpus = (uint32_t)cpu_count;
    return copy_to_user(ARG1, &info, sizeof(info)) ? 0 : -EFAULT;
}

int64_t sys_getrandom(struct interrupt_frame *f) {
    uint64_t length = ARG2;
    if (ARG3 & ~(uint64_t)(GRND_NONBLOCK | GRND_RANDOM)) return -EINVAL;
    if (length > 256) length = 256;             /* a short read, as Linux allows */
    uint8_t bytes[256];
    random_bytes(bytes, length);
    return copy_to_user(ARG1, bytes, length) ? (int64_t)length : -EFAULT;
}

int64_t sys_reboot(struct interrupt_frame *f) {
    if (!caps_have(CAP_POWER)) return -EPERM;
    if (ARG1 == RB_SOON_OFF || ARG1 == RB_SOON_RESTART) {
        gfx_going_down(ARG1 == RB_SOON_OFF ? "Shutting down..." : "Restarting...");
        return 0;
    }
    if (ARG1 == RB_POWER_OFF) {
        power_off();                            /* syncs the disks first */
        return -EIO;                            /* still here: ACPI did not do it */
    }
    if (ARG1 == RB_SLEEP) return suspend(0);
    if (ARG1 != RB_AUTOBOOT) return -EINVAL;
    power_reboot();
}
