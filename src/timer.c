#include "timer.h"
#include "io.h"
#include "irq.h"
#include "thread.h"
#include "nmi.h"

/* The PIT (programmable interval timer) counts down from a number you choose,
   1,193,182 times per second, and raises IRQ 0 each time it reaches zero. */
#define PIT_FREQUENCY 1193182
#define PIT_CHANNEL0  0x40
#define PIT_COMMAND   0x43

static volatile uint64_t ticks;
static uint32_t ticks_per_second;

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
    return ticks;
}

void timer_sleep(uint64_t ms) {
    uint64_t target = ticks + (ms * ticks_per_second + 999) / 1000;
    while (ticks < target) {
        __asm__ volatile ("hlt");   /* sleep until the next interrupt */
    }
}
