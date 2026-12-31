#include <stddef.h>
#include "nmi.h"
#include "cpu.h"
#include "cpu_features.h"
#include "lapic.h"
#include "thread.h"
#include "print.h"
#include "panic.h"
#include "backtrace.h"
#include "string.h"
#include "lock.h"
#include "shell.h"
#include "ksyms.h"
#include "tsc.h"

#define CR4_FSGSBASE (1ull << 16)

bool fsgsbase_on;

/* Return from exceptions inside an NMI handler without iretq (nmi.asm).
   The nmi nested unsafe command switches it off, to show why. */
bool nmi_safe_return = true;

/* What each CPU found when its NMI arrived. The NMI handler only fills
   this in: printing could deadlock, if the NMI interrupted code that
   holds the console lock. The CPU that asked prints it. */
struct nmi_report {
    volatile bool wanted;       /* set by the asking CPU   */
    volatile bool done;         /* set by the handler      */
    uint64_t rip;
    bool user_mode;
    bool interrupts_on;
    uint64_t gs_before;         /* the GS base that was loaded */
    int thread_id;
    char thread_name[16];
};

static struct nmi_report reports[MAX_CPUS];

/* The lockup watchdog's question to one CPU, and its answer. */
struct lockup {
    volatile bool wanted;       /* asked, by NMI                         */
    volatile bool done;         /* answered by the NMI handler            */
    bool reported;              /* printed: wait for it to recover first  */
    uint64_t since;             /* its last heartbeat when it was asked   */
    uint64_t until;             /* when it was last seen to be stuck      */
    uint64_t rip;
    bool user_mode;
    int thread_id;
    char thread_name[16];
    struct backtrace trace;     /* how it got there, if not in user mode  */
};
static struct lockup lockups[MAX_CPUS];

void fsgsbase_init_cpu(bool use) {
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    if (use && cpu_has.fsgsbase) cr4 |= CR4_FSGSBASE;
    else cr4 &= ~CR4_FSGSBASE;
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4));
    fsgsbase_on = cpu_on.fsgsbase = (cr4 & CR4_FSGSBASE) != 0;
}

/* nmi nested: one CPU's NMI handler hits a breakpoint (int3), and while
   it is still running another NMI is sent to it. Each NMI moves `stage`
   on; the asking CPU waits for each stage. */
static struct {
    volatile int cpu;           /* the CPU under test, or -1 */
    volatile int stage;         /* 0: no test */
    volatile bool second_waited;   /* did the second NMI wait for the first? */
} nested_test = { .cpu = -1 };

static uint64_t rdtsc(void);

static void nested_test_step(struct cpu *c) {
    (void)c;
    if (nested_test.stage == 1) {               /* the first NMI */
        nested_test.stage = 2;
        __asm__ volatile ("int3");              /* an exception, and its return */
        nested_test.stage = 3;                  /* tell the asker: send the second */
        /* Keep going for 50 ms, so the second NMI arrives while we run. */
        uint64_t start = rdtsc();
        while (rdtsc() - start < 50 * tsc_per_ms) { }
        nested_test.stage = 4;                  /* the first NMI is done */
    } else if (nested_test.stage >= 3) {        /* the second NMI */
        nested_test.second_waited = nested_test.stage == 4;
        nested_test.stage = 5;
    }
}

void nmi_frame_convert(const struct nmi_frame *from, int vector, struct interrupt_frame *to) {
    memcpy(to, from, offsetof(struct nmi_frame, rip));      /* the 15 registers */
    to->vector = (uint64_t)vector;
    to->error_code = 0;
    to->rip = from->rip;
    to->cs = from->cs;
    to->rflags = from->rflags;
    to->rsp = from->rsp;
    to->ss = from->ss;
}

/* Called by nmi_entry when an NMI arrives while this CPU is still in its
   NMI handler: the first NMI's frame is gone, so there is no going back. */
__attribute__((noreturn)) void nmi_nested_panic(const struct nmi_frame *frame) {
    struct interrupt_frame registers;
    nmi_frame_convert(frame, 2, &registers);
    panic_with(&registers, "an NMI arrived inside an NMI handler: a breakpoint's iretq let it in early, "
               "and its frame went over the first one's");
}

/* Called by nmi_entry, with the kernel's GS loaded. Keep it short, and
   take no locks: the NMI may have interrupted their holder. */
void nmi_handler(struct nmi_frame *frame, uint64_t gs_before) {
    if (panic_started()) panic_stop_cpu(frame);     /* back only on a CPU that is panicking */
    struct cpu *c = cpu_current();
    c->nmis++;
    if (nested_test.cpu == c->index && nested_test.stage != 0) {
        nested_test_step(c);
        return;
    }
    struct lockup *l = &lockups[c->index];
    if (l->wanted) {
        l->rip = frame->rip;
        l->user_mode = (frame->cs & 3) == 3;
        if (!l->user_mode) backtrace_from(&l->trace, frame->rip, frame->rsp, frame->rbp);
        struct thread *t = c->current;
        l->thread_id = t ? t->id : -1;
        memcpy(l->thread_name, t ? t->name : "?", sizeof(l->thread_name));
        l->wanted = false;
        __atomic_store_n(&l->done, true, __ATOMIC_RELEASE);
    }
    struct nmi_report *r = &reports[c->index];
    if (!r->wanted) return;     /* not ours to report (QEMU's monitor can send them too) */
    r->rip = frame->rip;
    r->user_mode = (frame->cs & 3) == 3;
    r->interrupts_on = (frame->rflags & (1 << 9)) != 0;
    r->gs_before = gs_before;
    struct thread *t = c->current;
    r->thread_id = t ? t->id : -1;
    memcpy(r->thread_name, t ? t->name : "?", sizeof(r->thread_name));
    r->wanted = false;
    __atomic_store_n(&r->done, true, __ATOMIC_RELEASE);
}

/* Time stamp counter ticks in a millisecond, measured by measure_tsc.
   With interrupts off we cannot count timer ticks, but the TSC still runs. */
static void measure_tsc(void) {
    if (tsc_per_ms != 0) return;            /* measure it once, against the timer */
    uint64_t start = rdtsc();
    thread_sleep(100);
    tsc_per_ms = (rdtsc() - start) / 100;
}

static uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

/* nmi hang: a kernel thread that switches interrupts off and spins. A
   normal interrupt cannot reach its CPU; an NMI can. */
static volatile bool hang_started, hang_release;

static void hang_thread(void *arg) {
    (void)arg;
    __asm__ volatile ("cli");
    hang_started = true;
    /* Spin until released, but never longer than 3 seconds. */
    uint64_t start = rdtsc();
    while (!hang_release && rdtsc() - start < 3000 * tsc_per_ms) { }
    __asm__ volatile ("sti");
}

void nmi_report_all(bool hang) {
    measure_tsc();
    if (hang) {
        hang_started = hang_release = false;
        thread_create("hang", hang_thread, NULL);
        /* Wait without sleeping: while we run, this CPU is busy, so the
           thread goes to (or is stolen by) another one. */
        uint64_t start = rdtsc();
        while (!hang_started && rdtsc() - start < 1000 * tsc_per_ms) { }
        if (!hang_started) kprintf("The hang thread did not start; carrying on.\n");
    }

    uint64_t flags = interrupts_off();      /* stay on this CPU */
    struct cpu *me = cpu_current();
    for (int i = 0; i < cpu_count; i++) {
        if (&cpus[i] == me || !cpus[i].online) continue;
        reports[i].done = false;
        reports[i].wanted = true;
        lapic_send_nmi(cpus[i].lapic_id);
    }
    /* Wait for the answers: an NMI cannot be held off, so they come at
       once (we give them 100 ms). */
    uint64_t start = rdtsc();
    while (rdtsc() - start < 100 * tsc_per_ms) {
        bool all = true;
        for (int i = 0; i < cpu_count; i++) {
            if (&cpus[i] != me && cpus[i].online && !__atomic_load_n(&reports[i].done, __ATOMIC_ACQUIRE)) all = false;
        }
        if (all) break;
    }
    int my_index = me->index;
    interrupts_restore(flags);
    hang_release = true;

    kprintf("NMI entry: %s\n", fsgsbase_on ? "FSGSBASE: save the GS base, load the kernel's"
                                           : "read IA32_GS_BASE, swapgs if it is not the kernel's");
    for (int i = 0; i < cpu_count; i++) {
        if (!cpus[i].online) continue;
        if (i == my_index) {
            kprintf("  CPU %d: sent the NMIs\n", i);
            continue;
        }
        struct nmi_report *r = &reports[i];
        if (!r->done) {
            kprintf("  CPU %d: did not answer\n", i);
            continue;
        }
        kprintf("  CPU %d: %s at %p", i, r->user_mode ? "user mode" : "kernel", (void *)r->rip);
        uint64_t offset;
        const char *name = r->user_mode ? NULL : ksyms_lookup(r->rip, NULL, &offset);
        if (name) kprintf(" (%s+0x%lx)", name, offset);
        kprintf(", ");
        if (r->thread_id < 0) kprintf("idle");          /* idle threads have no id */
        else kprintf("thread %d (%s)", r->thread_id, r->thread_name);
        kprintf(", interrupts %s\n", r->interrupts_on ? "on" : "OFF");
        kprintf("         GS base was %p: %s\n", (void *)r->gs_before,
                r->gs_before == (uint64_t)&cpus[i] ? "the kernel's" : "the program's");
    }
}

/* Wait up to `ms` milliseconds for the nested test to reach `stage`. */
static bool wait_for_stage(int stage, uint64_t ms) {
    uint64_t start = rdtsc();
    while (nested_test.stage < stage) {
        if (rdtsc() - start > ms * tsc_per_ms) return false;
    }
    return true;
}

void nmi_nested_test(bool safe) {
    measure_tsc();
    uint64_t flags = interrupts_off();      /* stay on this CPU */
    struct cpu *me = cpu_current();
    struct cpu *target = &cpus[me->index == 1 ? 2 : 1];
    if (target->index >= cpu_count || !target->online) {
        interrupts_restore(flags);
        shell_error("nmi: nested needs a second CPU\n");
        return;
    }
    nmi_safe_return = safe;
    nested_test.second_waited = false;
    nested_test.cpu = target->index;
    nested_test.stage = 1;
    lapic_send_nmi(target->lapic_id);
    bool hit = wait_for_stage(3, 100);      /* back from its breakpoint */
    if (hit) lapic_send_nmi(target->lapic_id);
    bool done = hit && wait_for_stage(5, 200);
    nested_test.stage = 0;
    nested_test.cpu = -1;
    nmi_safe_return = true;
    interrupts_restore(flags);

    int n = target->index;
    if (!hit) {
        kprintf("  CPU %d: did not get back from its breakpoint\n", n);
        return;
    }
    kprintf("  CPU %d: in its NMI handler, hit a breakpoint and came back\n", n);
    kprintf("  CPU %d: got a second NMI while the first was still running\n", n);
    if (!done) {
        kprintf("  CPU %d: the second NMI was not handled\n", n);
        return;
    }
    kprintf("  CPU %d: the second NMI %s\n", n, nested_test.second_waited
            ? "waited until the first one had returned" : "ran INSIDE the first one");
}

/* ---- Debug exceptions and machine checks --------------------------------- */

#define MSR_MCG_CAP     0x179
#define MSR_MCG_STATUS  0x17A
#define MSR_MCG_CTL     0x17B
#define MSR_MC0_CTL     0x400           /* bank i: CTL 0x400 + 4i, STATUS + 1 */
#define CR4_MCE         (1ull << 6)
#define MCG_STATUS_RIPV 1               /* the interrupted code can carry on */

static uint64_t rdmsr64(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static void wrmsr64(uint32_t msr, uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

/* What each CPU's debug and machine check handlers saw. Like the NMI
   reports, the handlers only write it down; the traps command prints. */
struct trap_record {
    uint64_t debug_count, debug_rip, debug_gs;
    bool debug_user;
    uint64_t mce_count, mce_bank, mce_status, mcg_status;
};
static struct trap_record traps[MAX_CPUS];

void mce_init_cpu(void) {
    if (!cpu_has.mce || !cpu_has.mca) return;
    uint64_t cap = rdmsr64(MSR_MCG_CAP);
    if (cap & (1u << 8)) wrmsr64(MSR_MCG_CTL, ~0ull);           /* MCG_CTL is there */
    for (uint32_t bank = 0; bank < (cap & 0xFF); bank++) {
        wrmsr64(MSR_MC0_CTL + 4 * bank, ~0ull);                 /* report every error */
        wrmsr64(MSR_MC0_CTL + 4 * bank + 1, 0);                 /* clear old ones */
    }
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4 | CR4_MCE));
    cpu_on.mce = cpu_on.mca = true;
}

void debug_handler(struct nmi_frame *frame, uint64_t gs_before) {
    struct trap_record *t = &traps[cpu_current()->index];
    t->debug_count++;
    t->debug_rip = frame->rip;
    t->debug_user = (frame->cs & 3) == 3;
    t->debug_gs = gs_before;
    frame->rflags &= ~(1ull << 8);  /* clear the trap flag: one step is enough */
}

void debug_from_program(struct interrupt_frame *frame) {
    struct trap_record *t = &traps[cpu_current()->index];
    t->debug_count++;
    t->debug_rip = frame->rip;
    t->debug_user = true;
    t->debug_gs = 0;
    frame->rflags &= ~(1ull << 8);  /* as above */
}

void machine_check_handler(struct nmi_frame *frame, uint64_t gs_before) {
    (void)gs_before;
    struct trap_record *t = &traps[cpu_current()->index];
    t->mce_count++;
    t->mcg_status = rdmsr64(MSR_MCG_STATUS);
    uint64_t banks = rdmsr64(MSR_MCG_CAP) & 0xFF;
    for (uint32_t bank = 0; bank < banks; bank++) {
        uint64_t status = rdmsr64(MSR_MC0_CTL + 4 * bank + 1);
        if (status >> 63) {                     /* VAL: this bank has an error */
            t->mce_bank = bank;
            t->mce_status = status;
            wrmsr64(MSR_MC0_CTL + 4 * bank + 1, 0);
        }
    }
    if (!(t->mcg_status & MCG_STATUS_RIPV)) {
        /* The CPU cannot say where to carry on: nothing to go back to. */
        struct interrupt_frame registers;
        nmi_frame_convert(frame, 18, &registers);
        panic_with(&registers, "machine check, bank %lu status 0x%016lx", t->mce_bank, t->mce_status);
    }
    /* Clear MCIP ("machine check in progress"): a second machine check
       while it is set shuts the CPU down. */
    wrmsr64(MSR_MCG_STATUS, 0);
}

void traps_report(void) {
    for (int i = 0; i < cpu_count; i++) {
        struct trap_record *t = &traps[i];
        kprintf("  CPU %d: %lu NMIs, %lu debug exceptions, %lu machine checks, %lu lockups\n",
                i, cpus[i].nmis, t->debug_count, t->mce_count, cpus[i].lockups);
        if (t->debug_count) {
            kprintf("         last debug exception: %s at %p, GS base was %p\n",
                    t->debug_user ? "user mode" : "kernel", (void *)t->debug_rip,
                    (void *)t->debug_gs);
        }
        if (t->mce_count) {
            kprintf("         last machine check: bank %lu, status 0x%016lx, MCG_STATUS 0x%lx\n",
                    t->mce_bank, t->mce_status, t->mcg_status);
        }
    }
}

/* ---- The lockup watchdog ------------------------------------------------------ */

#define WATCHDOG_LIMIT_MS 1000              /* interrupts off for longer: report it */
#define WATCHDOG_EVERY_MS 100

static bool watchdog_on = true;
static uint64_t last_poll;

bool watchdog_needs_tick(int cpu) {
    return watchdog_on && cpu < 2 && cpu_count > 1;
}

void watchdog_enable(bool on) {
    watchdog_on = on;
}

bool watchdog_enabled(void) {
    return watchdog_on;
}

/* In a timer interrupt (interrupts off). Cheap: one compare, and at most
   every 100 ms a look at each CPU. */
static void poll(bool may_print) {
    if (!watchdog_on || tsc_per_ms == 0) return;
    uint64_t now = tsc_now();
    uint64_t last = __atomic_load_n(&last_poll, __ATOMIC_RELAXED);
    /* Who may not print leaves it to who may, as long as there is one. */
    if (now - last < (may_print ? 1 : 2) * WATCHDOG_EVERY_MS * tsc_per_ms) return;
    /* One CPU polls at a time: whoever moves last_poll on. */
    if (!__atomic_compare_exchange_n(&last_poll, &last, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    struct cpu *me = cpu_current();
    for (int i = 0; i < cpu_count; i++) {
        struct cpu *c = &cpus[i];
        struct lockup *l = &lockups[i];
        /* This CPU itself is fine, but may have to print that it was not: it
           can be the one that looks each time. */
        if (!c->online || (c == me && !l->done)) continue;
        uint64_t beat = __atomic_load_n(&c->heartbeat_tsc, __ATOMIC_ACQUIRE);
        bool stuck = c != me && !c->timer_stopped && beat != 0 && now > beat &&
                     now - beat > WATCHDOG_LIMIT_MS * tsc_per_ms;
        if (stuck) l->until = now;
        if (!l->done) {
            if (!stuck) {
                l->reported = false;            /* (again) fine */
            } else if (!l->reported && !l->wanted) {
                l->since = beat;
                l->wanted = true;
                lapic_send_nmi(c->lapic_id);    /* its answer comes at once */
            }
            continue;                           /* printed at a later poll */
        }
        /* Also if it is fine again by now: maybe nobody could print until then. */
        if (may_print && !print_busy()) {
            l->done = false;
            l->reported = stuck;
            c->lockups++;
            kprintf_error("\nwatchdog: CPU %d has had interrupts off for %lu ms: ", i,
                          tsc_to_us(l->until - l->since) / 1000);
            if (l->user_mode) kprintf_error("in user mode at %p", (void *)l->rip);
            else kprintf_error("in the kernel");
            if (l->thread_id < 0) kprintf_error(" (idle)\n");
            else kprintf_error(" (thread %d, %s)\n", l->thread_id, l->thread_name);
            if (!l->user_mode) backtrace_print(&l->trace, kprintf_error);
        }
    }
}

void watchdog_poll(void) {
    poll(true);
}

void watchdog_poll_quietly(void) {
    poll(false);
}

/* watchdog test: spin with interrupts off for 1.5 s on another CPU, and
   see that the watchdog reported it. */
static volatile bool spin_started;

static void spin_thread(void *arg) {
    (void)arg;
    __asm__ volatile ("cli");
    spin_started = true;
    uint64_t start = rdtsc();
    while (rdtsc() - start < 1500 * tsc_per_ms) { }
    __asm__ volatile ("sti");
}

bool watchdog_test(void) {
    if (cpu_count < 2) return false;
    uint64_t before = 0;
    for (int i = 0; i < cpu_count; i++) before += cpus[i].lockups;
    spin_started = false;
    thread_create("stuck", spin_thread, NULL);
    thread_sleep(2500);                     /* it spins, the watchdog notices */
    uint64_t after = 0;
    for (int i = 0; i < cpu_count; i++) after += cpus[i].lockups;
    return spin_started && after > before;
}
