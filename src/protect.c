#include "protect.h"
#include "smpcall.h"
#include "print.h"

#define CR0_WP   (1ull << 16)
#define CR4_SMEP (1ull << 20)
#define CR4_SMAP (1ull << 21)

bool smep_supported, smap_supported;

static uint64_t read_cr4(void) {
    uint64_t value;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(value));
    return value;
}

static void write_cr4(uint64_t value) {
    __asm__ volatile ("mov %0, %%cr4" : : "r"(value) : "memory");
}

/* CPUID leaf 7, subleaf 0: "structured extended features".
   EBX bit 7 is SMEP, bit 20 is SMAP. */
static void detect(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (eax < 7) return;                        /* no leaf 7 at all */
    __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    smep_supported = ebx & (1u << 7);
    smap_supported = ebx & (1u << 20);
}

/* Set or clear the two CR4 bits on the CPU running this. */
static void set_on_this_cpu(void *on) {
    uint64_t cr4 = read_cr4() & ~(CR4_SMEP | CR4_SMAP);
    if (on) {
        if (smep_supported) cr4 |= CR4_SMEP;
        if (smap_supported) cr4 |= CR4_SMAP;
    }
    write_cr4(cr4);
}

void protect_init_cpu(void) {
    static bool detected;
    if (!detected) {                            /* the BSP comes first */
        detect();
        detected = true;
    }
    /* Without WP the kernel itself may write to read-only pages, and its code
       and constants would only look protected. Limine sets it; make sure. */
    uint64_t cr0;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    if (!(cr0 & CR0_WP)) __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0 | CR0_WP) : "memory");
    user_access_end();                          /* start with AC clear */
    set_on_this_cpu((void *)1);
}

void protect_set(bool on) {
    smp_call_others(set_on_this_cpu, on ? (void *)1 : NULL);
    set_on_this_cpu(on ? (void *)1 : NULL);
}

void protect_status(void) {
    uint64_t cr4 = read_cr4();
    kprintf("SMEP: %s\n", !smep_supported ? "not supported by this CPU" :
                          (cr4 & CR4_SMEP) ? "on" : "off");
    kprintf("SMAP: %s\n", !smap_supported ? "not supported by this CPU" :
                          (cr4 & CR4_SMAP) ? "on" : "off");
}
