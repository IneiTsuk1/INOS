#include <stddef.h>
#include "cpu.h"
#include "cpu_features.h"
#include "fpu.h"
#include "limine.h"
#include "print.h"
#include "kstack.h"
#include "vmm.h"
#include "idt.h"
#include "timer.h"
#include "lapic.h"
#include "tlb.h"
#include "nmi.h"
#include "thread.h"
#include "smpcall.h"
#include "protect.h"
#include "canary.h"
#include "syscall.h"
#include "tsc.h"

struct cpu cpus[MAX_CPUS];
int cpu_count;

/* smp.asm loads cpu->stack_top from offset 8. */
_Static_assert(offsetof(struct cpu, stack_top) == 8, "smp.asm expects stack_top at offset 8");
/* The compiler reads the canary from gs:16 (-mstack-protector-guard-offset). */
_Static_assert(offsetof(struct cpu, stack_canary) == 16, "the Makefile expects the canary at gs:16");
/* nmi.asm and interrupts.asm read in_nmi at offset 24. */
_Static_assert(offsetof(struct cpu, in_nmi) == 24, "nmi.asm expects in_nmi at offset 24");
/* syscall_entry.asm finds the kernel stack and a scratch slot here. */
_Static_assert(offsetof(struct cpu, syscall_stack) == 32, "syscall_entry.asm expects syscall_stack at 32");
_Static_assert(offsetof(struct cpu, syscall_user_rsp) == 40, "syscall_entry.asm expects syscall_user_rsp at 40");
_Static_assert(offsetof(struct cpu, syscall_iretq) == 48, "syscall_entry.asm expects syscall_iretq at 48");

/* Ask Limine to start the other CPUs and park them, waiting for us. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_mp_request mp_request = {
    .id = LIMINE_MP_REQUEST_ID,
    .revision = 0,
    .flags = 0,                 /* xAPIC mode: no x2APIC */
};

/* The kernel's page tables, for smp.asm: an AP starts on Limine's. */
uint64_t kernel_cr3;

/* In smp.asm. */
void ap_entry(struct limine_mp_info *info);

/* The local APIC ID of the CPU running this, from the CPUID instruction
   (leaf 1, bits 24-31 of EBX). */
uint32_t cpu_apic_id(void) {
    return cpuid(1, 0).ebx >> 24;
}

void cpu_init_bsp(void) {
    struct cpu *c = &cpus[0];
    c->self = c;
    c->index = 0;
    c->lapic_id = cpu_apic_id();
    c->online = true;
    cpu_count = 1;
    cpu_set_gs(c);
    smp_calls_ready = true;     /* GS works: smp_call_poll may look for "this CPU" */
}

#define MSR_GS_BASE        0xC0000101   /* the GS base the CPU uses now          */
#define MSR_KERNEL_GS_BASE 0xC0000102   /* the other one: swapgs exchanges them  */

static void write_msr(uint32_t msr, uint64_t value) {
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

void cpu_set_gs(struct cpu *cpu) {
    /* In the kernel, GS points at this CPU's struct cpu. The value user
       programs get starts as 0; swapgs swaps the two on every entry to and
       exit from the kernel. */
    write_msr(MSR_GS_BASE, (uint64_t)cpu);
    write_msr(MSR_KERNEL_GS_BASE, 0);
}

/* Where an AP arrives, on its own stack and our page tables (smp.asm).
   No canary check in here: GS is not set up yet when it starts, and it
   never returns anyway. */
__attribute__((no_stack_protector)) void ap_main(struct cpu *c) {
    c->stack_canary = canary_new();     /* for the idle thread this code becomes */
    gdt_load(c);
    cpu_set_gs(c);              /* after gdt_load, which loads a 0 selector into GS */
    idt_load();
    /* We switch the same things on here as on the first CPU, and threads
       move between them: one that lacks something stays out. */
    const char *missing;
    if (!cpu_features_match(&missing)) {
        kprintf("CPU %d: not used, it has no %s\n", c->index, missing);
        for (;;) __asm__ volatile ("cli; hlt");
    }
    protect_init_cpu();         /* SMEP and SMAP on this CPU too (step 39) */
    tlb_init_cpu();             /* global pages and PCIDs too (step 44) */
    vmm_init_pat_cpu();         /* the same PAT as the BSP: write-combining is entry 1 */
    fpu_init_cpu();             /* SSE for programs (item 66) */
    fsgsbase_init_cpu(fsgsbase_on);  /* the same FSGSBASE setting as the BSP (step 45) */
    syscall_init_cpu();         /* the syscall instruction works here too */
    mce_init_cpu();             /* and machine checks */
    lapic_enable();
    lapic_timer_start();        /* its own timer, 100 times a second */
    __atomic_store_n(&c->online, true, __ATOMIC_RELEASE);
    kprintf("CPU %d: online, local APIC ID %u\n", c->index, c->lapic_id);
    threads_run_ap();           /* become this CPU's idle thread, and run threads */
}

static int cpus_online(void) {
    int n = 0;
    for (int i = 0; i < cpu_count; i++) {
        if (__atomic_load_n(&cpus[i].online, __ATOMIC_ACQUIRE)) n++;
    }
    return n;
}

void smp_init(void) {
    struct limine_mp_response *r = mp_request.response;
    if (r == NULL) {
        kprintf("SMP: the bootloader started no other CPUs.\n");
        return;
    }
    kprintf("SMP: %lu CPUs, the BSP has local APIC ID %u\n", r->cpu_count, r->bsp_lapic_id);
    kernel_cr3 = vmm_kernel_space();

    for (uint64_t i = 0; i < r->cpu_count; i++) {
        struct limine_mp_info *info = r->cpus[i];
        if (info->lapic_id == r->bsp_lapic_id) continue;      /* that is us */
        if (cpu_count == MAX_CPUS) break;
        void *stack = kstack_alloc("idle");
        if (stack == NULL) break;

        struct cpu *c = &cpus[cpu_count];
        if (!gdt_guard_stacks(c)) kprintf("CPU %d: its exception stacks have no guard pages\n", cpu_count);
        c->self = c;
        c->index = cpu_count;
        c->lapic_id = info->lapic_id;
        c->stack_top = (uint64_t)stack + KSTACK_SIZE;
        cpu_count++;

        /* Everything the AP needs must be written before it is released:
           the "release" store makes sure it sees all of it. */
        info->extra_argument = (uint64_t)c;
        __atomic_store_n((uint64_t *)&info->goto_address, (uint64_t)ap_entry, __ATOMIC_RELEASE);
    }

    /* Wait up to a second for them all to say hello. */
    uint64_t give_up = timer_ticks() + 100;
    while (cpus_online() < cpu_count && timer_ticks() < give_up) {
        __asm__ volatile ("hlt");
    }
    kprintf("SMP: %d of %d CPUs online\n", cpus_online(), cpu_count);
}

void cpu_list(void) {
    kprintf("Idle CPUs wait with %s.\n", idle_mwait() ? "mwait" : "hlt");
    for (int i = 0; i < cpu_count; i++) {
        char running[16];
        thread_running_on(i, running);
        /* How busy it has been since it started: the share of its time
           not spent in its idle thread (from the TSC, so a CPU whose
           timer is stopped while idle still counts right). */
        uint64_t total = tsc_now() - cpus[i].start_tsc;
        uint64_t idle = cpu_idle_tsc(i);
        uint64_t busy = total && idle < total ? 100 - idle * 100 / total : 0;
        uint64_t halted_tsc = cpus[i].halted_tsc;
        uint64_t since = cpus[i].halt_start;           /* halted right now: count that too */
        if (since && tsc_now() > since) halted_tsc += tsc_now() - since;
        uint64_t halted = total ? halted_tsc * 100 / total : 0;
        if (halted > 100) halted = 100;
        kprintf("  CPU %d  %s  %3lu%% busy  %3lu%% halted (C1)  %4lu IPIs  %2d waiting  %3lu stolen  %3lu moved in  %6lu timer irqs%s  running %s\n",
                i, i == 0 ? "BSP" : "AP ", busy, halted, cpus[i].ipis,
                cpus[i].queue.length, cpus[i].steals, cpus[i].moved_in, cpus[i].timer_interrupts,
                cpus[i].timer_stopped ? " (stopped)" : "", running);
    }
}
