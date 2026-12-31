#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Floating point in programs (item 66). The kernel itself never uses the
   x87, SSE or AVX registers (it is built with -mno-sse), so they belong to
   user threads only. A thread that has never used them costs nothing: it
   runs with CR0.TS set, and its first floating-point instruction traps
   (#NM, vector 7), which gives it a clean state. From then on its state
   is saved (in struct thread) when it is switched out, and loaded when it
   is switched in. Signal handlers get a clean state;
   the interrupted one is kept in the signal frame and comes back with
   sigreturn.

   On a CPU with AVX, CR4.OSXSAVE and XCR0 turn it on, and the state is
   saved with XSAVE: FXSAVE's 512 bytes, a 64-byte header, and the upper
   halves of ymm0-ymm15. On any other CPU it is FXSAVE's part alone, and an
   AVX instruction is SIGILL. AVX-512 stays off: its registers would need
   an area of about 2.7 KiB, more than a signal stack of MINSIGSTKSZ. */
#define FPU_AREA  (512 + 64 + 256)
#define FPU_ALIGN 64                /* what XSAVE and XRSTOR insist on */

/* A thread's saved state. kmalloc promises only 16-byte alignment, so there
   is room to find an aligned area inside (fpu.c). All zero is a valid
   start: XSAVE does not write the reserved bytes, and XRSTOR checks them. */
struct fpu_state {
    uint8_t bytes[FPU_AREA + FPU_ALIGN - 16] __attribute__((aligned(16)));
};

struct thread;

/* Turn on SSE (CR4.OSFXSR, OSXMMEXCPT), AVX if there is any (CR4.OSXSAVE,
   XCR0) and x87 error reporting on this CPU, and set CR0.TS. The first call
   (the first CPU's) decides about AVX for them all. */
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

/* Signals: save the current thread's state into `area` (FPU_AREA bytes,
   zeroed, FPU_ALIGN aligned) and give it a clean one; true if it had any.
   And back: `saved` is what fpu_signal_save said (if false, the handler's
   state is dropped). The program could write to `area` meanwhile: restore
   takes the kernel's own copy, and puts right what the CPU would refuse. */
bool fpu_signal_save(uint8_t *area);
void fpu_signal_restore(bool saved, uint8_t *area);
