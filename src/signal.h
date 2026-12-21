#pragma once
#include <stdint.h>

struct interrupt_frame;

/* Signals (Ctrl+C, kill): a program can catch one with a handler, which
   the kernel runs as if the program had called it from wherever it was,
   on its own stack. When the handler returns, the C library's trampoline
   calls sigreturn, which puts every register back as it was.

   signal(sig, handler, trampoline) -> the old handler. */
int64_t signal_set_handler(uint64_t sig, uint64_t handler, uint64_t trampoline);

/* kill(id, sig): send a signal to another program. */
int64_t signal_kill(uint64_t id, uint64_t sig);

/* sigreturn: the end of a handler. Rewrites the whole frame. */
void signal_return(struct interrupt_frame *frame);

/* On the way back to user mode: if a signal is waiting, either end the
   program (its default action) or make the frame enter its handler. */
void signal_deliver(struct interrupt_frame *frame);
