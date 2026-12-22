#include "fpu.h"
#include "thread.h"
#include "string.h"
#include "print.h"

#define CR0_MP (1ull << 1)          /* WAIT/FWAIT trap with TS, too */
#define CR0_EM (1ull << 2)          /* clear: there is an FPU */
#define CR0_TS (1ull << 3)          /* the next FPU instruction traps (#NM) */
#define CR0_NE (1ull << 5)          /* x87 errors as exceptions, not IRQ 13 */
#define CR4_OSFXSR     (1ull << 9)  /* FXSAVE/FXRSTOR and SSE */
#define CR4_OSXMMEXCPT (1ull << 10) /* SSE errors as #XM */
#define MXCSR_DEFAULT 0x1F80        /* every exception masked, round to nearest */

static uint8_t clean[FPU_AREA] __attribute__((aligned(16)));
static uint32_t mxcsr_mask = 0xFFBF;

static inline uint64_t read_cr0(void) {
    uint64_t v;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(uint64_t v) {
    __asm__ volatile ("mov %0, %%cr0" : : "r"(v) : "memory");
}

static inline void fxsave(void *area) {
    __asm__ volatile ("fxsave64 (%0)" : : "r"(area) : "memory");
}

static inline void fxrstor(const void *area) {
    __asm__ volatile ("fxrstor64 (%0)" : : "r"(area) : "memory");
}

static inline void clts(void) {
    __asm__ volatile ("clts" ::: "memory");
}

static inline void stts(void) {
    uint64_t cr0 = read_cr0();
    if (!(cr0 & CR0_TS)) write_cr0(cr0 | CR0_TS);
}

void fpu_init_cpu(void) {
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4 | CR4_OSFXSR | CR4_OSXMMEXCPT) : "memory");
    write_cr0((read_cr0() & ~(CR0_EM | CR0_TS)) | CR0_MP | CR0_NE);
    static bool made;
    if (!made) {
        /* The state a program starts with: x87 reset, SSE exceptions masked. */
        uint32_t mxcsr = MXCSR_DEFAULT;
        __asm__ volatile ("fninit; ldmxcsr %0" : : "m"(mxcsr));
        fxsave(clean);
        uint32_t mask;
        memcpy(&mask, clean + 28, 4);           /* MXCSR_MASK: 0 means the default */
        if (mask) mxcsr_mask = mask;
        made = true;
    }
    write_cr0(read_cr0() | CR0_TS);
}

bool fpu_trap(bool from_user) {
    struct thread *t = thread_current();
    if (!from_user || t->address_space == 0 || t->fpu_used) return false;
    clts();
    fxrstor(clean);
    t->fpu_used = true;
    return true;
}

void fpu_switch(struct thread *old, struct thread *next) {
    if (old->fpu_used) fxsave(old->fpu);    /* TS is clear while it runs */
    if (next->fpu_used) {
        clts();
        fxrstor(next->fpu);
    } else {
        stts();
    }
}

void fpu_fork(struct thread *child) {
    struct thread *t = thread_current();
    child->fpu_used = t->fpu_used;
    if (t->fpu_used) fxsave(child->fpu);    /* ours, live */
}

void fpu_exec(void) {
    thread_current()->fpu_used = false;
    stts();
}

bool fpu_signal_save(uint8_t *area) {
    struct thread *t = thread_current();
    if (!t->fpu_used) return false;
    fxsave(area);
    fxrstor(clean);                         /* the handler starts clean */
    return true;
}

void fpu_signal_restore(bool saved, const uint8_t *area) {
    struct thread *t = thread_current();
    if (!saved) {                           /* it had none: drop the handler's */
        t->fpu_used = false;
        stts();
        return;
    }
    uint8_t copy[FPU_AREA] __attribute__((aligned(16)));
    memcpy(copy, area, FPU_AREA);
    uint32_t mxcsr;
    memcpy(&mxcsr, copy + 24, 4);
    mxcsr &= mxcsr_mask;                    /* a reserved bit would make FXRSTOR fault */
    memcpy(copy + 24, &mxcsr, 4);
    if (!t->fpu_used) {
        clts();
        t->fpu_used = true;
    }
    fxrstor(copy);
}
