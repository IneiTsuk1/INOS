#pragma once
#include <stdbool.h>

void serial_init(void);
void serial_putc(char c);

/* For a panic: the same, but it does not wait forever for a port that does
   not answer. */
void serial_panic_putc(char c);

/* Serial console input (item 51): take COM1's receive interrupt (IRQ 4)
   and pass what is typed to the keyboard buffer, so the shell can be used
   with no screen and keyboard (QEMU's -serial stdio, or a real serial
   cable). Terminal escape sequences become arrow and editing keys. */
void serial_input_init(void);

/* Has anything been typed on the serial port yet? The line editor then
   echoes there too. */
bool serial_input_seen(void);

/* Check the receive path without a cable: in the UART's loopback mode
   what we send comes straight back. Sends a test line and returns how
   many of its bytes came back through the interrupt (all of them: 16). */
int serial_loopback_test(void);

/* Bytes received, and how many were lost because the buffer was full. */
void serial_list(void);
