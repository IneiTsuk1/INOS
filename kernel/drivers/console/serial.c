#include <stdint.h>
#include "serial.h"
#include "suspend.h"
#include "io.h"
#include "irq.h"
#include "keyboard.h"
#include "timer.h"
#include "string.h"
#include "print.h"

/* COM1, the first serial port, starts at I/O port 0x3F8.
   Its registers are at fixed offsets from there. */
#define COM1 0x3F8

#define DATA          (COM1 + 0)  /* byte to send / byte received        */
#define INT_ENABLE    (COM1 + 1)  /* which events raise an interrupt     */
#define FIFO_CONTROL  (COM1 + 2)  /* the chip's small send/receive queue */
#define LINE_CONTROL  (COM1 + 3)  /* data bits, parity, stop bits        */
#define MODEM_CONTROL (COM1 + 4)
#define LINE_STATUS   (COM1 + 5)  /* "can I send yet?"                   */
#define SCRATCH       (COM1 + 7)  /* for nothing                         */

#define IER_RECEIVED  0x01        /* interrupt when a byte has arrived   */
#define LSR_DATA      0x01        /* a byte is waiting in DATA           */
#define LSR_EMPTY     0x20        /* room to send a byte                 */
#define MCR_READY     0x03        /* DTR and RTS: "we are here"          */
#define MCR_OUT2      0x08        /* on PCs, lets the UART's IRQ through */
#define MCR_LOOPBACK  0x10        /* what we send comes back to us       */
#define IRQ_COM1      4

/* Many PCs have no serial port. Then nothing answers at its addresses, and
   reads give all ones, or on some chipsets all zeros: "never ready". */
static bool present;

/* The chip has a register that keeps what is written to it and does nothing. */
static bool answers(void) {
    outb(SCRATCH, 0x5A);
    if (inb(SCRATCH) != 0x5A) return false;
    outb(SCRATCH, 0xA5);
    return inb(SCRATCH) == 0xA5;
}

/* Wait until there is room for a byte. One takes 0.3 ms. If there is none
   after about a second, the port is broken: do without it from then on. */
static bool can_send(void) {
    for (int tries = 1000000; present && (inb(LINE_STATUS) & LSR_EMPTY) == 0; ) {
        if (--tries == 0) present = false;
    }
    return present;
}

void serial_init(void) {
    present = answers();
    if (!present) return;
    outb(INT_ENABLE, 0x00);     /* no interrupts yet (serial_input_init) */
    outb(LINE_CONTROL, 0x80);   /* unlock the speed (divisor) registers   */
    outb(DATA, 0x03);           /* divisor low byte: 115200 / 3 = 38400   */
    outb(INT_ENABLE, 0x00);     /* divisor high byte                      */
    outb(LINE_CONTROL, 0x03);   /* lock again; 8 data bits, no parity, 1 stop bit */
    outb(FIFO_CONTROL, 0xC7);   /* turn on and clear the queues           */
    outb(MODEM_CONTROL, MCR_READY);  /* tell the other end we are ready   */
}

void serial_putc(char c) {
    if (c == '\n') {
        serial_putc('\r');      /* terminals expect "\r\n" for a new line */
    }
    if (can_send()) outb(DATA, (uint8_t)c);
}

void serial_panic_putc(char c) {
    if (c == '\n') serial_panic_putc('\r');
    if (can_send()) outb(DATA, (uint8_t)c);
}

/* ---- Input (item 51) ------------------------------------------------------ */

static bool seen;
static uint64_t received;

/* The loopback test catches bytes here instead of the keyboard buffer. */
static volatile bool testing;
static char test_bytes[64];
static volatile int test_count;

/* Terminals send ESC [ X for arrow keys, ESC [ N ~ for others. */
static enum { PLAIN, ESCAPE, BRACKET } state;
static int number;              /* the N in ESC [ N ~ */

static void deliver(int key) {
    seen = true;
    if (suspend_input("something came on the serial port")) return;
    keyboard_type_shell(key);   /* not to a desktop window */
}

static void handle_byte(uint8_t c) {
    received++;
    if (testing) {
        if (test_count < (int)sizeof(test_bytes)) test_bytes[test_count++] = (char)c;
        return;
    }
    switch (state) {
    case ESCAPE:
        if (c == '[' || c == 'O') {
            state = BRACKET;
            number = 0;
            return;
        }
        state = PLAIN;
        deliver(27);                            /* a lone Escape, then this byte */
        break;
    case BRACKET:
        if (c >= '0' && c <= '9') {
            number = number * 10 + (c - '0');
            return;
        }
        state = PLAIN;
        switch (c) {
        case 'A': deliver(KEY_UP); return;
        case 'B': deliver(KEY_DOWN); return;
        case 'C': deliver(KEY_RIGHT); return;
        case 'D': deliver(KEY_LEFT); return;
        case 'H': deliver(KEY_HOME); return;
        case 'F': deliver(KEY_END); return;
        case '~':
            if (number == 1 || number == 7) deliver(KEY_HOME);
            else if (number == 4 || number == 8) deliver(KEY_END);
            else if (number == 3) deliver(KEY_DELETE);
            else if (number == 5) deliver(KEY_PAGE_UP);
            else if (number == 6) deliver(KEY_PAGE_DOWN);
            return;
        default:
            return;                             /* a sequence we do not know */
        }
    case PLAIN:
        break;
    }
    if (c == 27) {
        state = ESCAPE;
        return;
    }
    if (c == '\r') c = '\n';                    /* Enter sends CR */
    else if (c == '\n') return;                 /* ... or CR LF: one Enter */
    else if (c == 0x7F) c = '\b';               /* Backspace sends DEL */
    deliver(c);
}

static void serial_irq(void) {
    /* Take everything the FIFO holds: one interrupt can mean many bytes. */
    for (int i = 0; i < 64 && (inb(LINE_STATUS) & LSR_DATA); i++) handle_byte(inb(DATA));
}

void serial_input_init(void) {
    if (!present) return;
    while (inb(LINE_STATUS) & LSR_DATA) inb(DATA);  /* throw away anything old */
    irq_register(IRQ_COM1, serial_irq);
    outb(MODEM_CONTROL, MCR_READY | MCR_OUT2);
    outb(INT_ENABLE, IER_RECEIVED);
}

bool serial_input_seen(void) {
    return seen;
}

int serial_loopback_test(void) {
    static const char line[] = "inos loopback 51";   /* 16 bytes */
    if (!present) return 0;
    test_count = 0;
    testing = true;
    outb(MODEM_CONTROL, MCR_READY | MCR_OUT2 | MCR_LOOPBACK);
    for (const char *p = line; *p; p++) {
        if (can_send()) outb(DATA, (uint8_t)*p);
    }
    /* The interrupt takes them; give it up to 100 ms. */
    uint64_t until = timer_ticks() + 10;
    while (test_count < (int)sizeof(line) - 1 && timer_ticks() < until) __asm__ volatile ("pause");
    outb(MODEM_CONTROL, MCR_READY | MCR_OUT2);
    testing = false;
    int matched = 0;
    for (int i = 0; i < test_count && i < (int)sizeof(line) - 1; i++) {
        if (test_bytes[i] == line[i]) matched++;
    }
    return matched;
}

void serial_list(void) {
    if (!present) {
        kprintf("Serial COM1: none\n");
        return;
    }
    kprintf("Serial COM1: %lu bytes received; console input %s\n", received,
            seen ? "in use" : "waiting for the first key");
}
