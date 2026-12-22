#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Floating point in programs (item 66). The kernel itself never uses the
   x87 or SSE registers (it is built with -mno-sse), so they belong to
   user threads only. A thread that has never used them costs nothing: it
   runs with CR0.TS set, and its first floating-point instruction traps
   (#NM, vector 7), which gives it a clean state. From then on its state
   is saved (FXSAVE, 512 bytes, in struct thread) when it is switched out,
   and loaded when it is switched in. Signal handlers get a clean state;
   the interrupted one is kept in the signal frame and comes back with
   sigreturn. */
#define FPU_AREA 512

struct thread;

/* Turn on SSE (CR4.OSFXSR, OSXMMEXCPT) and x87 error reporting on this
   CPU, and set CR0.TS. The first call also makes the clean state. */
void fpu_init_cpu(void);

/* #NM: the current thread used the FPU. False if it is not a program's
   thread (a kernel bug). */
bool fpu_trap(bool from_user);

/* From schedule(), with interrupts off: save old's state, and load
   next's or set CR0.TS. */
void fpu_switch(struct thread *old, struct thread *next);

/* fork: the child starts with a copy of the caller's live state. */
void fpu_fork(struct thread *child);

/* execve: the new program starts with none. */
void fpu_exec(void);

/* Signals: save the current thread's state into `area` (16-byte aligned)
   and give it a clean one; true if it had any. And back: `saved` is what
   fpu_signal_save said (if false, the handler's state is dropped). */
bool fpu_signal_save(uint8_t *area);
void fpu_signal_restore(bool saved, const uint8_t *area);
