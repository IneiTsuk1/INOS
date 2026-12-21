#include "lapic.h"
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

/* Local APIC registers: offsets from its base address. Each is 32 bits,
   on a 16-byte boundary. Every CPU sees ITS OWN local APIC at the same address. */
#define LAPIC_ID            0x020
#define LAPIC_EOI           0x0B0   /* write 0: "end of interrupt"            */
#define LAPIC_SPURIOUS      0x0F0   /* spurious vector + the APIC on/off bit  */
#define LAPIC_ICR_LOW       0x300   /* interrupt command: what to send ...    */
#define LAPIC_ICR_HIGH      0x310   /* ... and to whom                        */
#define LAPIC_LVT_TIMER     0x320   /* the timer's vector and mode            */
#define LAPIC_LVT_LINT0     0x350   /* the LINT0 pin, where the PIC is wired  */
#define LAPIC_TIMER_INITIAL 0x380   /* the timer counts down from this ...    */
#define LAPIC_TIMER_CURRENT 0x390   /* ... and this is where it is now        */
#define LAPIC_TIMER_DIVIDE  0x3E0   /* how much to slow the timer's clock     */

#define LVT_MASKED       (1u << 16)
#define TIMER_PERIODIC   (1u << 17)  /* reload and repeat, like the PIT      */
#define TIMER_DIVIDE_16  0x3
#define ICR_PENDING      (1u << 12)  /* "still being sent"                   */
#define ICR_ASSERT       (1u << 14)  /* level "assert": needed for fixed IPIs */

static volatile uint32_t *lapic;
uint64_t tsc_per_ms;                    /* tsc.h */
static uint32_t counts_per_tick;     /* timer counts in 10 ms (one 100 Hz tick) */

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

void lapic_init_bsp(void) {
    uint64_t lapic_phys = read_msr(0x1B) & 0xFFFFF000;   /* IA32_APIC_BASE */
    uint64_t lapic_virt = lapic_phys + hhdm_offset;
    if (!vmm_map(lapic_virt, lapic_phys, PTE_WRITABLE | PTE_NO_CACHE | PTE_NO_EXECUTE)) {
        kprintf("LAPIC: out of memory for page tables\n");
        for (;;) __asm__ volatile ("cli; hlt");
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

void lapic_timer_init(void) {
    /* The timer runs at the CPU's bus clock, which differs between machines.
       Count how far it gets in 100 ms of PIT time, then divide. */
    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_16);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);            /* count, but no interrupt */

    uint64_t start = timer_ticks();
    while (timer_ticks() == start) __asm__ volatile ("hlt");   /* line up with a tick */
    lapic_write(LAPIC_TIMER_INITIAL, 0xFFFFFFFF);
    uint64_t tsc_start = tsc_now();             /* the TSC's rate, in the same 100 ms */
    start = timer_ticks();
    while (timer_ticks() < start + 10) __asm__ volatile ("hlt");  /* 10 ticks = 100 ms */
    uint32_t left = lapic_read(LAPIC_TIMER_CURRENT);
    tsc_per_ms = (tsc_now() - tsc_start) / 100;
    lapic_write(LAPIC_TIMER_INITIAL, 0);                 /* stop it */

    counts_per_tick = (0xFFFFFFFF - left) / 10;
    kprintf("Local APIC timer: %u counts per 10 ms; TSC: %lu MHz\n", counts_per_tick, tsc_per_ms / 1000);
    lapic_timer_start();
}

void lapic_timer_start(void) {
    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_16);
    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_VECTOR | TIMER_PERIODIC);
    lapic_write(LAPIC_TIMER_INITIAL, counts_per_tick);   /* writing this starts it */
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
    lapic_write(LAPIC_TIMER_INITIAL, 0);         /* 0 stops it */
    c->timer_stopped = true;
    c->tickless_sleeps++;
}

void lapic_timer_resume(void) {
    struct cpu *c = cpu_current();
    if (!c->timer_stopped) return;
    c->timer_stopped = false;
    c->heartbeat_tsc = tsc_now();               /* the watchdog counts from now */
    c->timer_speedup = profile_running() ? PROFILE_SPEEDUP : 1;
    c->timer_subtick = 0;
    lapic_write(LAPIC_TIMER_INITIAL, counts_per_tick / c->timer_speedup);
}

void lapic_timer_tick(void) {
    struct cpu *c = cpu_current();
    c->timer_interrupts++;
    c->heartbeat_tsc = tsc_now();               /* interrupts reach this CPU */
    watchdog_poll();
    /* The profiler wants samples more often than 100 Hz: each CPU speeds
       its own timer up (or back down) at its next interrupt, and passes
       only every PROFILE_SPEEDUP-th one on to the scheduler. */
    uint32_t want = profile_running() ? PROFILE_SPEEDUP : 1;
    if (c->timer_speedup != want) {
        c->timer_speedup = want;
        c->timer_subtick = 0;
        lapic_write(LAPIC_TIMER_INITIAL, counts_per_tick / want);
    }
    if (++c->timer_subtick >= c->timer_speedup) {
        c->timer_subtick = 0;
        c->timer_ticks++;
        scheduler_tick_cpu();   /* this CPU's time slice (thread.c) */
    }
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

void ipi_received(void) {
    /* Another CPU made a thread ready while we were idle (wake_a_cpu in
       thread.c): look for it at the end of this interrupt. */
    struct cpu *c = cpu_current();
    c->ipis++;
    c->need_switch = true;
    lapic_eoi();
}
