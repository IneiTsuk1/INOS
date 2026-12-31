#include "lapic.h"
#include "cpu_features.h"
#include "profile.h"
#include "memory.h"
#include "vmm.h"
#include "cpu.h"
#include "timer.h"
#include "print.h"
#include "thread.h"
#include "tsc.h"
#include "lock.h"
#include "nmi.h"
#include "refclock.h"
#include "panic.h"

/* Local APIC registers: offsets from its base address. Each is 32 bits,
   on a 16-byte boundary. Every CPU sees ITS OWN local APIC at the same address. */
#define LAPIC_ID            0x020
#define LAPIC_EOI           0x0B0   /* write 0: "end of interrupt"            */
#define LAPIC_SPURIOUS      0x0F0   /* spurious vector + the APIC on/off bit  */
#define LAPIC_IRR           0x200   /* 256 bits in 8 registers: interrupts waiting */
#define LAPIC_ICR_LOW       0x300   /* interrupt command: what to send ...    */
#define LAPIC_ICR_HIGH      0x310   /* ... and to whom                        */
#define LAPIC_LVT_TIMER     0x320   /* the timer's vector and mode            */
#define LAPIC_LVT_LINT0     0x350   /* the LINT0 pin, where the PIC is wired  */
#define LAPIC_TIMER_INITIAL 0x380   /* the timer counts down from this ...    */
#define LAPIC_TIMER_CURRENT 0x390   /* ... and this is where it is now        */
#define LAPIC_TIMER_DIVIDE  0x3E0   /* how much to slow the timer's clock     */

#define LVT_MASKED       (1u << 16)
#define TIMER_PERIODIC   (1u << 17)  /* reload and repeat, like the PIT      */
#define TIMER_TSC_DEADLINE (2u << 17) /* fire when the TSC reaches an MSR    */
#define MSR_TSC_DEADLINE 0x6E0
#define TIMER_DIVIDE_16  0x3
#define ICR_PENDING      (1u << 12)  /* "still being sent"                   */
#define ICR_ASSERT       (1u << 14)  /* level "assert": needed for fixed IPIs */

static volatile uint32_t *lapic;
uint64_t tsc_per_ms;                    /* tsc.h */
static uint32_t counts_per_tick;     /* timer counts in 10 ms (one 100 Hz tick) */
static bool tsc_deadline;            /* in the TSC-deadline mode */

static uint32_t lapic_read(uint32_t reg) {
    return lapic[reg / 4];
}

static void lapic_write(uint32_t reg, uint32_t value) {
    lapic[reg / 4] = value;
}

static uint64_t read_msr(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static void write_msr(uint32_t msr, uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

void lapic_init_bsp(void) {
    uint64_t lapic_phys = read_msr(0x1B) & 0xFFFFF000;   /* IA32_APIC_BASE */
    uint64_t lapic_virt = lapic_phys + hhdm_offset;
    if (!vmm_map(lapic_virt, lapic_phys, PTE_WRITABLE | PTE_NO_CACHE | PTE_NO_EXECUTE)) {
        panic("LAPIC: out of memory for page tables");
    }
    lapic = (volatile uint32_t *)lapic_virt;

    lapic_enable();
    /* Limine masks LINT0, which is where the PIC is wired on PCs. Set it
       to "ExtINT" so PIC interrupts get through. Only on the BSP: the
       keyboard and the PIT should interrupt one CPU, not all of them. */
    lapic_write(LAPIC_LVT_LINT0, 0x700);   /* delivery mode ExtINT, not masked */
}

void lapic_enable(void) {
    /* Bit 8 switches the APIC on; the low byte is the vector it uses for a
       spurious interrupt (one that was cancelled before it was delivered). */
    lapic_write(LAPIC_SPURIOUS, 0x100 | SPURIOUS_VECTOR);
}

void lapic_mask_lint0(void) {
    lapic_write(LAPIC_LVT_LINT0, LVT_MASKED);
}

void lapic_eoi(void) {
    lapic_write(LAPIC_EOI, 0);
}

/* The reference clock, the APIC timer and the TSC at one moment. They can only
   be read one after another, and the host of a virtual machine may stop us in
   between, for longer than we can allow. So read them a few times, and take the
   time when it went fastest. */
struct moment {
    uint64_t reference, tsc;
    uint32_t left;                      /* of the APIC timer's count */
};

static struct moment read_clocks(void) {
    struct moment best = { 0 };
    uint64_t shortest = UINT64_MAX;
    for (int i = 0; i < 16; i++) {
        uint64_t before = tsc_now();
        uint64_t reference = refclock_read();
        uint32_t left = lapic_read(LAPIC_TIMER_CURRENT);
        uint64_t took = tsc_now() - before;
        if (took >= shortest) continue;
        shortest = took;
        best = (struct moment){ .reference = reference, .tsc = before + took / 2, .left = left };
    }
    return best;
}

/* Measure the timer and the TSC against a reference clock (item 49):
   count how far each gets while it advances by about 50 ms. Interrupts
   play no part, so the result is as exact as the reference itself. */
static bool measure_with_refclock(uint32_t *counts_10ms) {
    uint64_t hz = refclock_hz();
    if (hz == 0) return false;
    lapic_write(LAPIC_TIMER_INITIAL, 0xFFFFFFFF);
    struct moment start = read_clocks();
    while (refclock_read() - start.reference < hz / 20) __asm__ volatile ("pause");
    struct moment end = read_clocks();
    uint64_t elapsed = end.reference - start.reference; /* in reference counts */
    tsc_per_ms = (end.tsc - start.tsc) * hz / (elapsed * 1000);
    *counts_10ms = (uint32_t)((uint64_t)(start.left - end.left) * hz / (elapsed * 100));
    return true;
}

/* Without one: 100 ms of PIT ticks, lined up with a tick. */
static void measure_with_pit(uint32_t *counts_10ms) {
    uint64_t start = timer_ticks();
    while (timer_ticks() == start) __asm__ volatile ("hlt");   /* line up with a tick */
    lapic_write(LAPIC_TIMER_INITIAL, 0xFFFFFFFF);
    uint64_t tsc_start = tsc_now();             /* the TSC's rate, in the same 100 ms */
    start = timer_ticks();
    while (timer_ticks() < start + 10) __asm__ volatile ("hlt");  /* 10 ticks = 100 ms */
    uint32_t left = lapic_read(LAPIC_TIMER_CURRENT);
    tsc_per_ms = (tsc_now() - tsc_start) / 100;
    *counts_10ms = (0xFFFFFFFF - left) / 10;
}

/* Does the TSC-deadline mode do what CPUID says? Without a timer nothing
   would ever wake, so try it once: arm it for 100 us from now with
   interrupts off, and watch for its interrupt to wait in the APIC, not
   before its time. (Once they are on again, it counts as one early tick.) */
static bool tsc_deadline_works(void) {
    uint64_t flags = interrupts_off();
    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | TIMER_TSC_DEADLINE);
    __asm__ volatile ("mfence" ::: "memory");       /* see lapic_timer_start */
    uint64_t deadline = tsc_now() + tsc_per_ms / 10;
    write_msr(MSR_TSC_DEADLINE, deadline);
    uint64_t now;
    bool fired;
    do {
        fired = lapic_read(LAPIC_IRR + LAPIC_TIMER_VECTOR / 32 * 0x10) & (1u << (LAPIC_TIMER_VECTOR % 32));
        now = tsc_now();
    } while (!fired && now < deadline + tsc_per_ms * 50);
    if (!fired) lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
    interrupts_restore(flags);
    return fired && now >= deadline;
}

void lapic_timer_init(void) {
    /* The timer runs at the CPU's bus clock, which differs between machines. */
    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_16);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);            /* count, but no interrupt */
    if (!measure_with_refclock(&counts_per_tick)) measure_with_pit(&counts_per_tick);
    lapic_write(LAPIC_TIMER_INITIAL, 0);                 /* stop it */

    tsc_deadline = cpu_has.tsc_deadline;
    if (tsc_deadline && !tsc_deadline_works()) {
        kprintf("Local APIC timer: the CPU's TSC-deadline mode does not work\n");
        tsc_deadline = false;
    }
    cpu_on.tsc_deadline = tsc_deadline;
    cpu_on.invariant_tsc = cpu_has.invariant_tsc;       /* the clocks count on it */
    kprintf("Local APIC timer: %u counts per 10 ms; TSC: %lu MHz; %s; measured against %s\n",
            counts_per_tick, tsc_per_ms / 1000, tsc_deadline ? "TSC-deadline mode" : "one-shot mode",
            refclock_name() ? refclock_name() : "the PIT");
    lapic_timer_start();
}

void lapic_timer_list(void) {
    kprintf("TSC: %lu.%03lu MHz\n", tsc_per_ms / 1000, tsc_per_ms % 1000);
    kprintf("Local APIC timer: %u counts per 10 ms, %s\n", counts_per_tick,
            tsc_deadline ? "TSC-deadline mode" : "one-shot mode");
}

/* The timer fires once per arming, at the next thing this CPU must do:
   its next time-slice tick (while it runs threads), the moment its
   first sleeping thread is due, or a change in a reservation's budget. With neither, it is off. In TSC-deadline
   mode we give it that TSC value itself; otherwise we convert the time
   left into timer counts (at most a second's worth: it fires, finds
   nothing due, and arms again). Interrupts are off: only this CPU
   touches its own timer. */
static uint64_t tick_period(const struct cpu *c) {
    return tsc_per_ms * 10 / (c->timer_speedup ? c->timer_speedup : 1);
}

void lapic_timer_arm(void) {
    struct cpu *c = cpu_current();
    uint64_t when = c->timer_stopped ? 0 : c->next_tick_tsc;
    uint64_t wake = c->queue.next_wake_tsc;
    if (wake && (when == 0 || wake < when)) when = wake;
    uint64_t event = c->sched_event_tsc;
    if (event && (when == 0 || event < when)) when = event;
    if (tsc_deadline) {
        write_msr(MSR_TSC_DEADLINE, when);      /* 0 disarms it; a past time fires at once */
        return;
    }
    if (when == 0) {
        lapic_write(LAPIC_TIMER_INITIAL, 0);    /* 0 stops it */
        return;
    }
    uint64_t now = tsc_now();
    uint64_t left = when > now ? when - now : 0;
    if (left > tsc_per_ms * 1000) left = tsc_per_ms * 1000;
    uint64_t counts = left * counts_per_tick / (tsc_per_ms * 10);
    lapic_write(LAPIC_TIMER_INITIAL, counts ? (uint32_t)counts : 1);
}

void lapic_timer_start(void) {
    struct cpu *c = cpu_current();
    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_16);
    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | (tsc_deadline ? TIMER_TSC_DEADLINE : 0));
    /* The SDM asks for a fence between the switch to TSC-deadline mode
       and the first write of the deadline. */
    __asm__ volatile ("mfence" ::: "memory");
    if (c->timer_speedup == 0) c->timer_speedup = 1;
    c->timer_stopped = false;
    c->next_tick_tsc = tsc_now() + tick_period(c);
    lapic_timer_arm();
}

/* Tickless idle. An idle CPU has nothing to time-slice, so its timer
   would only wake it 100 times a second to find nothing to do. The idle
   thread stops it before it halts; anything that gives the CPU work
   reaches it another way (an IPI from the CPU that made a thread ready,
   or a device's interrupt), and the scheduler starts the timer again
   when it switches to a real thread. The PIT's IRQ 0 keeps the clock and
   wakes sleeping threads, so time does not stop. Interrupts are off in
   both functions: only this CPU changes its own timer. */
void lapic_timer_stop(void) {
    struct cpu *c = cpu_current();
    if (c->timer_stopped) return;
    if (c->index == 0 && timer_missing()) return;   /* there is no IRQ 0: this timer keeps the clock */
    c->timer_stopped = true;
    c->tickless_sleeps++;
    lapic_timer_arm();                          /* only for sleepers now, if any */
}

void lapic_timer_resume(void) {
    struct cpu *c = cpu_current();
    if (!c->timer_stopped) return;
    c->timer_stopped = false;
    c->heartbeat_tsc = tsc_now();               /* the watchdog counts from now */
    c->timer_speedup = profile_running() ? PROFILE_SPEEDUP : 1;
    c->timer_subtick = 0;
    c->next_tick_tsc = tsc_now() + tick_period(c);
    lapic_timer_arm();
}

void lapic_timer_tick(void) {
    struct cpu *c = cpu_current();
    uint64_t now = tsc_now();
    c->timer_interrupts++;
    c->heartbeat_tsc = now;                     /* interrupts reach this CPU */
    watchdog_poll();
    if (!c->timer_stopped && now >= c->next_tick_tsc) {
        /* The profiler wants samples more often than 100 Hz: each CPU
           speeds its own ticks up (or back down) at its next one, and
           passes only every PROFILE_SPEEDUP-th on to the scheduler. */
        uint32_t want = profile_running() ? PROFILE_SPEEDUP : 1;
        if (c->timer_speedup != want) {
            c->timer_speedup = want;
            c->timer_subtick = 0;
        }
        /* The next tick: one period after this one was due, so ticks keep
           their rate; or a period from now, if we fell far behind. */
        c->next_tick_tsc += tick_period(c);
        if (c->next_tick_tsc <= now) c->next_tick_tsc = now + tick_period(c);
        if (++c->timer_subtick >= c->timer_speedup) {
            c->timer_subtick = 0;
            c->timer_ticks++;
            if (c->index == 0) timer_poll();
            scheduler_tick_cpu();   /* this CPU's time slice (scheduler.c) */
        }
    }
    uint64_t wake = c->queue.next_wake_tsc;
    if (wake && now >= wake) thread_wake_sleepers(now);
    if (c->sched_event_tsc && now >= c->sched_event_tsc) {
        c->sched_event_tsc = 0;                 /* schedule() finds the next one */
        c->need_switch = true;
    }
    lapic_timer_arm();
    lapic_eoi();
}

/* The ICR is written in two halves: an interrupt in between that sends an
   IPI of its own (the lockup watchdog does, from the timer) would change
   the destination under us. So interrupts are off while we write it. */
void lapic_send_ipi(uint32_t lapic_id, uint8_t vector) {
    uint64_t flags = interrupts_off();
    /* Wait for the last IPI from this CPU to go out. */
    while (lapic_read(LAPIC_ICR_LOW) & ICR_PENDING) __asm__ volatile ("pause");
    lapic_write(LAPIC_ICR_HIGH, lapic_id << 24);         /* destination: bits 24-31 */
    lapic_write(LAPIC_ICR_LOW, vector | ICR_ASSERT);     /* writing the low half sends it */
    interrupts_restore(flags);
}

void lapic_send_nmi(uint32_t lapic_id) {
    uint64_t flags = interrupts_off();
    while (lapic_read(LAPIC_ICR_LOW) & ICR_PENDING) __asm__ volatile ("pause");
    lapic_write(LAPIC_ICR_HIGH, lapic_id << 24);
    /* Delivery mode 4 (bits 8-10) is NMI: the vector is ignored, and
       the CPU runs IDT entry 2 even with interrupts off. */
    lapic_write(LAPIC_ICR_LOW, (4u << 8) | ICR_ASSERT);
    interrupts_restore(flags);
}

void lapic_send_nmi_now(uint32_t lapic_id) {
    if (lapic == NULL) return;
    for (int i = 0; i < 1000000 && (lapic_read(LAPIC_ICR_LOW) & ICR_PENDING); i++) __asm__ volatile ("pause");
    lapic_write(LAPIC_ICR_HIGH, lapic_id << 24);
    lapic_write(LAPIC_ICR_LOW, (4u << 8) | ICR_ASSERT);
}

void ipi_received(void) {
    /* A thread became ready while we were idle, or one more urgent than the
       one that runs (poke_cpu in scheduler.c): look for it at the end of this
       interrupt. For the second kind need_switch is set already, or was, if
       we switched since: then nothing is left to do. */
    struct cpu *c = cpu_current();
    c->ipis++;
    if (c->current == c->idle) c->need_switch = true;
    lapic_eoi();
}
