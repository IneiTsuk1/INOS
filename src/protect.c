#include "protect.h"
#include "smpcall.h"
#include "print.h"

#define CR0_WP   (1ull << 16)
#define CR4_SMEP (1ull << 20)
#define CR4_SMAP (1ull << 21)

static uint64_t read_cr4(void) {
    uint64_t value;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(value));
    return value;
}

static void write_cr4(uint64_t value) {
    __asm__ volatile ("mov %0, %%cr4" : : "r"(value) : "memory");
}

/* Set or clear the two CR4 bits on the CPU running this. */
static void set_on_this_cpu(void *on) {
    uint64_t cr4 = read_cr4() & ~(CR4_SMEP | CR4_SMAP);
    if (on) {
        if (cpu_has.smep) cr4 |= CR4_SMEP;
        if (cpu_has.smap) cr4 |= CR4_SMAP;
    }
    write_cr4(cr4);
}

void protect_init_cpu(void) {
    /* Without WP the kernel itself may write to read-only pages, and its code
       and constants would only look protected. Limine sets it; make sure. */
    uint64_t cr0;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    if (!(cr0 & CR0_WP)) __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0 | CR0_WP) : "memory");
    user_access_end();                          /* start with AC clear */
    set_on_this_cpu((void *)1);
    cpu_on.smep = cpu_has.smep;
    cpu_on.smap = cpu_has.smap;
}

void protect_set(bool on) {
    smp_call_others(set_on_this_cpu, on ? (void *)1 : NULL);
    set_on_this_cpu(on ? (void *)1 : NULL);
    cpu_on.smep = on && cpu_has.smep;
    cpu_on.smap = on && cpu_has.smap;
}

void protect_status(void) {
    uint64_t cr4 = read_cr4();
    kprintf("SMEP: %s\n", !cpu_has.smep ? "not supported by this CPU" :
                          (cr4 & CR4_SMEP) ? "on" : "off");
    kprintf("SMAP: %s\n", !cpu_has.smap ? "not supported by this CPU" :
                          (cr4 & CR4_SMAP) ? "on" : "off");
}
