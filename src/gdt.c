#include <stdint.h>
#include "gdt.h"
#include "cpu.h"

/* What lgdt needs: the table's size minus one, and its address. */
struct __attribute__((packed)) gdt_pointer {
    uint16_t limit;
    uint64_t base;
};

/* No canary check in here: loading a selector into GS sets the GS base
   to 0, so gs:16, where the canary lives, is not readable until we set
   the base again at the end (step 40). */
__attribute__((no_stack_protector)) void gdt_load(struct cpu *cpu) {
    uint64_t *gdt = cpu->gdt;
    struct tss *tss = &cpu->tss;
    gdt[0] = 0;                        /* the CPU requires an empty first entry */
    gdt[1] = 0x00AF9A000000FFFF;       /* 0x08 kernel code: ring 0, 64-bit      */
    gdt[2] = 0x00CF92000000FFFF;       /* 0x10 kernel data: ring 0, writable    */
    gdt[3] = 0x00CFF2000000FFFF;       /* 0x18 user data:   ring 3, writable    */
    gdt[4] = 0x00AFFA000000FFFF;       /* 0x20 user code:   ring 3, 64-bit      */

    /* A known-good stack for double faults (IST 1), one per CPU: two CPUs
       faulting at once must not share it. */
    tss->ist[0] = (uint64_t)cpu->fault_stack + sizeof(cpu->fault_stack);
    /* And one for NMIs (IST 2, step 45). Just above where it starts, we
       keep a pointer to this CPU's struct cpu, for nmi_entry: it cannot
       trust GS. (The 16 bytes keep the stack 16-byte aligned.) */
    uint64_t nmi_top = (uint64_t)cpu->nmi_stack + sizeof(cpu->nmi_stack);
    *(struct cpu **)(nmi_top - 16) = cpu;
    tss->ist[1] = nmi_top - 16;
    /* The same for debug exceptions (IST 3) and machine checks (IST 4),
       which can also arrive before a stub's swapgs. */
    uint64_t debug_top = (uint64_t)cpu->debug_stack + sizeof(cpu->debug_stack);
    *(struct cpu **)(debug_top - 16) = cpu;
    tss->ist[2] = debug_top - 16;
    uint64_t mce_top = (uint64_t)cpu->mce_stack + sizeof(cpu->mce_stack);
    *(struct cpu **)(mce_top - 16) = cpu;
    tss->ist[3] = mce_top - 16;
    tss->iopb_offset = sizeof(*tss);

    /* The TSS descriptor is 16 bytes, so it fills entries 5 and 6. */
    uint64_t base = (uint64_t)tss;
    uint64_t limit = sizeof(*tss) - 1;
    gdt[5] = (limit & 0xFFFF)
           | ((base & 0xFFFFFF) << 16)
           | (0x89ull << 40)                    /* present, type 9: 64-bit TSS */
           | (((limit >> 16) & 0xF) << 48)
           | (((base >> 24) & 0xFF) << 56);
    gdt[6] = base >> 32;

    struct gdt_pointer pointer = { sizeof(cpu->gdt) - 1, (uint64_t)gdt };

    __asm__ volatile (
        "lgdt %0\n\t"
        /* Point the data segment registers at the kernel data entry. */
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%ss\n\t"
        "xor %%ax, %%ax\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        /* CS can't be set with mov: push the new CS and a return
           address, then "return" to the very next line. */
        "pushq $0x08\n\t"
        "lea 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n"
        "1:\n\t"
        /* Tell the CPU where the TSS is. */
        "mov $0x28, %%ax\n\t"
        "ltr %%ax\n\t"
        : : "m"(pointer) : "rax", "memory");
    cpu_set_gs(cpu);        /* GS points at this CPU again (step 40) */
}

void tss_set_rsp0(uint64_t stack_top) {
    struct cpu *c = cpu_current();
    c->tss.rsp[0] = stack_top;
    c->syscall_stack = stack_top;   /* the syscall instruction's stack, too */
}
