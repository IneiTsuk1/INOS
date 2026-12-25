#include "fpu.h"
#include "thread.h"
#include "lock.h"
#include "string.h"
#include "print.h"

#define CR0_MP (1ull << 1)          /* WAIT/FWAIT trap with TS, too */
#define CR0_EM (1ull << 2)          /* clear: there is an FPU */
#define CR0_TS (1ull << 3)          /* the next FPU instruction traps (#NM) */
#define CR0_NE (1ull << 5)          /* x87 errors as exceptions, not IRQ 13 */
#define CR4_OSFXSR     (1ull << 9)  /* FXSAVE/FXRSTOR and SSE */
#define CR4_OSXMMEXCPT (1ull << 10) /* SSE errors as #XM */
#define CR4_OSXSAVE    (1ull << 18) /* XSAVE, XRSTOR and XCR0, and programs may look */
#define CPUID1_ECX_XSAVE (1u << 26)
#define CPUID1_ECX_AVX   (1u << 28)
#define CPUID_XSTATE 0xD            /* the leaf about XSAVE's area */
#define XSTATE_X87 (1ull << 0)
#define XSTATE_SSE (1ull << 1)
#define XSTATE_AVX (1ull << 2)      /* the upper halves of ymm0-ymm15 */
#define FCW_DEFAULT   0x037F        /* x87: every exception masked, 64-bit precision */
#define MXCSR_DEFAULT 0x1F80        /* every exception masked, round to nearest */

/* Where things are in the area. */
#define AREA_FCW        0
#define AREA_MXCSR      24
#define AREA_MXCSR_MASK 28
#define AREA_HEADER     512         /* XSAVE's: which parts are there (8 bytes), then zeros */
#define AREA_HEADER_SIZE 64

/* The state a program starts with. Its header names no part, and XRSTOR
   resets the parts that are not named. */
static uint8_t clean[FPU_AREA] __attribute__((aligned(FPU_ALIGN)));
static uint32_t mxcsr_mask = 0xFFBF;
/* The parts XSAVE saves (XCR0); 0: no AVX here, FXSAVE is used. */
static uint64_t xstate;

static inline uint64_t read_cr0(void) {
    uint64_t v;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(uint64_t v) {
    __asm__ volatile ("mov %0, %%cr0" : : "r"(v) : "memory");
}

static void cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *eax, uint32_t *ebx, uint32_t *ecx) {
    uint32_t edx;
    __asm__ volatile ("cpuid" : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(edx)
                      : "a"(leaf), "c"(subleaf));
}

static inline void xsetbv(uint64_t value) {     /* XCR0 */
    __asm__ volatile ("xsetbv" : : "c"(0), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

/* The registers to `area` and back. CR0.TS must be clear. */
static inline void save(void *area) {
    if (xstate) {
        __asm__ volatile ("xsave64 (%0)" : : "r"(area), "a"((uint32_t)xstate),
                          "d"((uint32_t)(xstate >> 32)) : "memory");
    } else {
        __asm__ volatile ("fxsave64 (%0)" : : "r"(area) : "memory");
    }
}

static inline void load(const void *area) {
    if (xstate) {
        __asm__ volatile ("xrstor64 (%0)" : : "r"(area), "a"((uint32_t)xstate),
                          "d"((uint32_t)(xstate >> 32)) : "memory");
    } else {
        __asm__ volatile ("fxrstor64 (%0)" : : "r"(area) : "memory");
    }
}

/* The aligned area inside a thread's saved state. */
static inline uint8_t *area_of(struct thread *t) {
    uint64_t start = (uint64_t)t->fpu.bytes;
    return t->fpu.bytes + (-start & (FPU_ALIGN - 1));
}

static inline void clts(void) {
    __asm__ volatile ("clts" ::: "memory");
}

static inline void stts(void) {
    uint64_t cr0 = read_cr0();
    if (!(cr0 & CR0_TS)) write_cr0(cr0 | CR0_TS);
}

/* The parts to save with XSAVE on this machine; 0 to use FXSAVE. */
static uint64_t find_xstate(void) {
    uint32_t eax, ebx, ecx;
    cpuid(0, 0, &eax, &ebx, &ecx);
    if (eax < CPUID_XSTATE) return 0;
    cpuid(1, 0, &eax, &ebx, &ecx);
    if (!(ecx & CPUID1_ECX_XSAVE) || !(ecx & CPUID1_ECX_AVX)) return 0;
    uint64_t want = XSTATE_X87 | XSTATE_SSE | XSTATE_AVX;
    cpuid(CPUID_XSTATE, 0, &eax, &ebx, &ecx);
    if ((eax & want) != want) return 0;
    /* The AVX part's size and place: the area must hold it. */
    cpuid(CPUID_XSTATE, __builtin_ctzll(XSTATE_AVX), &eax, &ebx, &ecx);
    if ((uint64_t)ebx + eax > FPU_AREA) return 0;
    return want;
}

/* Make the clean state, and find the bits MXCSR has on this machine. */
static void make_clean(void) {
    static uint8_t now[FPU_AREA] __attribute__((aligned(FPU_ALIGN)));
    __asm__ volatile ("fxsave64 (%0)" : : "r"(now) : "memory");
    uint32_t mask;
    memcpy(&mask, now + AREA_MXCSR_MASK, sizeof(mask));     /* 0 means the default */
    if (mask) mxcsr_mask = mask;
    uint16_t fcw = FCW_DEFAULT;
    uint32_t mxcsr = MXCSR_DEFAULT;
    memcpy(clean + AREA_FCW, &fcw, sizeof(fcw));
    memcpy(clean + AREA_MXCSR, &mxcsr, sizeof(mxcsr));
}

void fpu_init_cpu(void) {
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT;
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4) : "memory");
    write_cr0((read_cr0() & ~(CR0_EM | CR0_TS)) | CR0_MP | CR0_NE);
    static bool made;
    if (!made) {
        make_clean();
        xstate = find_xstate();
        made = true;
    }
    if (xstate) {
        __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4 | CR4_OSXSAVE) : "memory");
        xsetbv(xstate);
    }
    write_cr0(read_cr0() | CR0_TS);
}

bool fpu_trap(bool from_user) {
    struct thread *t = thread_current();
    if (!from_user || t->address_space == 0 || t->fpu_used) return false;
    clts();
    load(clean);
    t->fpu_used = true;
    return true;
}

void fpu_switch(struct thread *old, struct thread *next) {
    if (old->fpu_used) save(area_of(old));  /* TS is clear while it runs */
    if (next->fpu_used) {
        clts();
        load(area_of(next));
    } else {
        stts();
    }
}

void fpu_fork(struct thread *child) {
    struct thread *t = thread_current();
    child->fpu_used = t->fpu_used;
    if (t->fpu_used) save(area_of(child));   /* ours, live */
}

void fpu_exec(void) {
    thread_current()->fpu_used = false;
    stts();
}

bool fpu_signal_save(uint8_t *area) {
    struct thread *t = thread_current();
    if (!t->fpu_used) return false;
    save(area);
    load(clean);                            /* the handler starts clean */
    return true;
}

void fpu_signal_restore(bool saved, uint8_t *area) {
    struct thread *t = thread_current();
    if (!saved) {                           /* it had none: drop the handler's */
        t->fpu_used = false;
        stts();
        return;
    }
    /* The program may have changed it, and a reserved bit in MXCSR or in
       XSAVE's header would make the load fault, here in the kernel. */
    uint32_t mxcsr;
    memcpy(&mxcsr, area + AREA_MXCSR, sizeof(mxcsr));
    mxcsr &= mxcsr_mask;
    memcpy(area + AREA_MXCSR, &mxcsr, sizeof(mxcsr));
    uint64_t parts;
    memcpy(&parts, area + AREA_HEADER, sizeof(parts));
    parts &= xstate;
    memset(area + AREA_HEADER, 0, AREA_HEADER_SIZE);
    memcpy(area + AREA_HEADER, &parts, sizeof(parts));
    /* No switch between these: schedule() goes by fpu_used, and would set
       CR0.TS again, or save registers that TS still guards. */
    uint64_t flags = interrupts_off();
    clts();
    t->fpu_used = true;
    load(area);
    interrupts_restore(flags);
}
