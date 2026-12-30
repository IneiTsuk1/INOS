#include "irq.h"
#include "io.h"
#include "lapic.h"
#include "print.h"
#include "ioapic.h"
#include "cpu.h"

/* The two 8259 PICs: a "master" for IRQ 0-7 and a "slave" for IRQ 8-15,
   chained to the master's IRQ 2. Each has a command and a data port. */
#define PIC1_COMMAND 0x20
#define PIC1_DATA    0x21
#define PIC2_COMMAND 0xA0
#define PIC2_DATA    0xA1
#define PIC_EOI      0x20    /* "end of interrupt" command */
#define PIC_READ_ISR 0x0B    /* ask which IRQ is being serviced */

#define IRQ_BASE_VECTOR 32   /* IRQ 0 becomes vector 32, IRQ 15 vector 47 */

static irq_handler handlers[16];

/* Step 37: once the I/O APIC is working, the PICs are switched off and
   each IRQ can go to any CPU. */
static bool using_ioapic;
static int target_cpu[16];          /* which CPU each IRQ is sent to */
static uint64_t counts[16];         /* how many times each IRQ came  */

/* Old hardware needs a moment between PIC commands; writing to port 0x80
   (an unused port) is the traditional way to wait a little. */
static void io_wait(void) {
    outb(0x80, 0);
}

static void pic_remap(void) {
    /* ICW1: start the setup sequence; an ICW4 will follow. */
    outb(PIC1_COMMAND, 0x11); io_wait();
    outb(PIC2_COMMAND, 0x11); io_wait();
    /* ICW2: the first vector each PIC uses. */
    outb(PIC1_DATA, IRQ_BASE_VECTOR);     io_wait();
    outb(PIC2_DATA, IRQ_BASE_VECTOR + 8); io_wait();
    /* ICW3: the slave is connected to the master's IRQ 2. */
    outb(PIC1_DATA, 0x04); io_wait();     /* master: "slave on line 2" (bit 2) */
    outb(PIC2_DATA, 0x02); io_wait();     /* slave: "my number is 2"          */
    /* ICW4: 8086 mode. */
    outb(PIC1_DATA, 0x01); io_wait();
    outb(PIC2_DATA, 0x01); io_wait();
    /* Mask every IRQ except line 2, which the slave needs to reach the CPU. */
    outb(PIC1_DATA, 0xFB);
    outb(PIC2_DATA, 0xFF);
}

void irq_init(void) {
    pic_remap();
    lapic_init_bsp();          /* lapic.c: lets PIC interrupts through */
    if (ioapic_init()) {
        /* Switch the PICs off for good: mask all 16 lines, and stop
           listening to them on LINT0. Even masked, a PIC can send a
           spurious IRQ 7, so it must be remapped (above) first. */
        outb(PIC1_DATA, 0xFF);
        outb(PIC2_DATA, 0xFF);
        lapic_mask_lint0();
        using_ioapic = true;
        kprintf("I/O APIC: in use; the 8259 PICs are off\n");
    }
}

bool irq_register(uint8_t irq, irq_handler handler) {
    if (irq >= 16 || (handlers[irq] && handlers[irq] != handler)) {
        kprintf_error("irq: IRQ %u is taken\n", irq);
        return false;
    }
    handlers[irq] = handler;
    if (using_ioapic) {
        target_cpu[irq] = 0;                       /* start on the BSP */
        ioapic_route(irq, IRQ_BASE_VECTOR + irq, cpus[0].lapic_id);
        return true;
    }
    if (irq < 8) {
        outb(PIC1_DATA, inb(PIC1_DATA) & ~(1 << irq));
    } else {
        outb(PIC2_DATA, inb(PIC2_DATA) & ~(1 << (irq - 8)));
    }
    return true;
}

/* Is the PIC really servicing this IRQ? (bit set in its In-Service Register) */
static int in_service(uint16_t command_port, uint8_t line) {
    outb(command_port, PIC_READ_ISR);
    return inb(command_port) & (1 << line);
}

void irq_dispatch(uint8_t irq) {
    if (using_ioapic) {
        __atomic_fetch_add(&counts[irq], 1, __ATOMIC_RELAXED);
        if (handlers[irq]) handlers[irq]();
        lapic_eoi();                /* the local APIC took this interrupt, not a PIC */
        return;
    }

    /* IRQ 7 and 15 can be "spurious": electrical noise that the PIC reports
       but did not really raise. Ignore them, and don't send an EOI for them
       (except to the master for a spurious 15, which it did see on line 2). */
    if (irq == 7 && !in_service(PIC1_COMMAND, 7)) return;
    if (irq == 15 && !in_service(PIC2_COMMAND, 7)) {
        outb(PIC1_COMMAND, PIC_EOI);
        return;
    }

    if (handlers[irq]) handlers[irq]();

    /* Tell the PIC(s) we are done, so they can send the next interrupt. */
    if (irq >= 8) outb(PIC2_COMMAND, PIC_EOI);
    outb(PIC1_COMMAND, PIC_EOI);
}

bool irq_route(uint8_t irq, int cpu) {
    if (!using_ioapic || irq >= 16 || handlers[irq] == NULL) return false;
    if (cpu < 0 || cpu >= cpu_count || !cpus[cpu].online) return false;
    target_cpu[irq] = cpu;
    ioapic_route(irq, IRQ_BASE_VECTOR + irq, cpus[cpu].lapic_id);
    return true;
}

void irq_list(void) {
    static const char *names[16] = { "timer (PIT)", "keyboard", 0, 0, "serial port", 0, 0, 0,
                                     "CMOS clock", 0, 0, 0, "mouse", 0, "disk", "disk" };
    if (!using_ioapic) {
        kprintf("  The 8259 PICs are in use: every IRQ goes to CPU 0.\n");
        return;
    }
    for (int irq = 0; irq < 16; irq++) {
        if (handlers[irq] == NULL) continue;
        kprintf("  IRQ %2d  input %2u  CPU %d  %6lu times  %s\n", irq, ioapic_gsi_for(irq),
                target_cpu[irq], counts[irq], names[irq] ? names[irq] : "");
    }
}

bool irq_balanceable(uint8_t irq) {
    return using_ioapic && irq < 16 && handlers[irq] != NULL;
}

uint64_t irq_count(uint8_t irq) {
    return __atomic_load_n(&counts[irq], __ATOMIC_RELAXED);
}

int irq_target(uint8_t irq) {
    return target_cpu[irq];
}
