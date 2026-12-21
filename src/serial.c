#include "serial.h"
#include "io.h"

/* COM1, the first serial port, starts at I/O port 0x3F8.
   Its registers are at fixed offsets from there. */
#define COM1 0x3F8

#define DATA          (COM1 + 0)  /* byte to send / byte received        */
#define INT_ENABLE    (COM1 + 1)  /* which events raise an interrupt     */
#define FIFO_CONTROL  (COM1 + 2)  /* the chip's small send/receive queue */
#define LINE_CONTROL  (COM1 + 3)  /* data bits, parity, stop bits        */
#define MODEM_CONTROL (COM1 + 4)
#define LINE_STATUS   (COM1 + 5)  /* "can I send yet?"                   */

void serial_init(void) {
    outb(INT_ENABLE, 0x00);     /* no interrupts: we will poll instead    */
    outb(LINE_CONTROL, 0x80);   /* unlock the speed (divisor) registers   */
    outb(DATA, 0x03);           /* divisor low byte: 115200 / 3 = 38400   */
    outb(INT_ENABLE, 0x00);     /* divisor high byte                      */
    outb(LINE_CONTROL, 0x03);   /* lock again; 8 data bits, no parity, 1 stop bit */
    outb(FIFO_CONTROL, 0xC7);   /* turn on and clear the queues           */
    outb(MODEM_CONTROL, 0x03);  /* tell the other end we are ready        */
}

void serial_putc(char c) {
    if (c == '\n') {
        serial_putc('\r');      /* terminals expect "\r\n" for a new line */
    }
    while ((inb(LINE_STATUS) & 0x20) == 0) {
        /* wait until the chip is ready for another byte */
    }
    outb(DATA, (uint8_t)c);
}
