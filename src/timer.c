#include "timer.h"
#include "io.h"
#include "irq.h"
#include "thread.h"
#include "nmi.h"
#include "print.h"
#include "tsc.h"

/* The PIT (programmable interval timer) counts down from a number you choose,
   1,193,182 times per second, and raises IRQ 0 each time it reaches zero. */
#define PIT_FREQUENCY 1193182
#define PIT_CHANNEL0  0x40
#define PIT_COMMAND   0x43

static volatile uint64_t ticks;
static uint32_t ticks_per_second;

/* Some newer PCs have the PIT switched off to save power, and then IRQ 0 never
   comes. The ticks are then counted from the TSC, from here on (0: they are not). */
static uint64_t tsc_start;

static void timer_tick(void) {
    ticks++;
    scheduler_tick(ticks);
    watchdog_poll();            /* also from here: this IRQ may reach a CPU whose own timer is stopped */
}

void timer_init(uint32_t hz) {
    ticks_per_second = hz;
    uint32_t divisor = PIT_FREQUENCY / hz;

    /* Command 0x34: channel 0, send the divisor low byte then high byte,
       mode 2 (rate generator: fire, reload, repeat). */
    outb(PIT_COMMAND, 0x34);
    outb(PIT_CHANNEL0, divisor & 0xFF);
    outb(PIT_CHANNEL0, (divisor >> 8) & 0xFF);

    irq_register(0, timer_tick);   /* IRQ 0 is the PIT */
}

uint64_t timer_ticks(void) {
    if (tsc_start) return (tsc_now() - tsc_start) / (tsc_per_ms * 1000 / ticks_per_second);
    return ticks;
}

void timer_check(void) {
    uint64_t before = ticks, until = tsc_now() + tsc_per_ms * 50;
    while (ticks == before && tsc_now() < until) __asm__ volatile ("pause");
    if (ticks != before) return;
    kprintf("Timer: the PIT does not tick; counting with the TSC instead\n");
    tsc_start = tsc_now();
}

bool timer_missing(void) {
    return tsc_start != 0;
}

void timer_poll(void) {
    if (tsc_start) scheduler_tick(timer_ticks());
}

void timer_sleep(uint64_t ms) {
    uint64_t target = timer_ticks() + (ms * ticks_per_second + 999) / 1000;
    while (timer_ticks() < target) {
        if (tsc_start) __asm__ volatile ("pause");  /* no interrupt need come */
        else __asm__ volatile ("hlt");              /* sleep until the next one */
    }
}
