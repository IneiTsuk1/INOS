#include "tlb.h"
#include "smpcall.h"
#include "memory.h"
#include "cpu.h"
#include "thread.h"
#include "vmm.h"
#include "lock.h"
#include "print.h"

#define CR4_PGE   (1ull << 7)       /* global pages                      */
#define CR4_PCIDE (1ull << 17)      /* process-context identifiers       */
#define CR3_NOFLUSH (1ull << 63)    /* with PCIDs: keep this PCID's entries */

struct range {
    uint64_t start, end;
};

static uint64_t shootdowns;

/* Forget the TLB entries for a range of pages, on the CPU that runs this. */
static void flush_range(void *arg) {
    const struct range *r = arg;
    if ((r->end - r->start) / PAGE_SIZE > 32) {
        /* Many pages: flush the whole TLB at once. Since step 44 kernel
           pages are global, and a CR3 load keeps them: switching CR4.PGE
           off and on again is what drops every entry, in every PCID. */
        uint64_t cr4;
        __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
        __asm__ volatile ("mov %0, %%cr4; mov %1, %%cr4"
                          : : "r"(cr4 & ~CR4_PGE), "r"(cr4) : "memory");
        return;
    }
    for (uint64_t page = r->start; page < r->end; page += PAGE_SIZE) {
        __asm__ volatile ("invlpg (%0)" : : "r"(page) : "memory");
    }
}

void tlb_shootdown(uint64_t start, uint64_t end) {
    struct range r = { start, end };
    flush_range(&r);                    /* this CPU */
    smp_call_others(flush_range, &r);   /* every other CPU, and wait for them */
    __atomic_fetch_add(&shootdowns, 1, __ATOMIC_RELAXED);
}

uint64_t tlb_shootdown_count(void) {
    return shootdowns;
}

/* ---- PCIDs (step 44) ----------------------------------------------------

   Without PCIDs, every CR3 load empties the TLB (except global pages), so
   a program that comes back to a CPU starts with a cold TLB. With PCIDs,
   each TLB entry is tagged with the PCID that was in CR3 (bits 0-11) when
   it was loaded, and only entries with the current PCID are used. Setting
   bit 63 when loading CR3 keeps the new PCID's old entries.

   The catch: entries of a PCID stay in a CPU's TLB after it switches
   away. If the program's mappings change, or the PCID is given to a new
   program, those entries are stale. We use a generation number per PCID:
   it goes up whenever its old entries become stale, and each CPU
   remembers the generation it last saw. A CPU that sees a newer one
   loads CR3 without bit 63, which drops that PCID's entries first. So no
   other CPU needs an IPI: it flushes lazily, only if it runs the program
   again. That holds while a program has one thread: no other CPU is
   running its address space at that moment. A program with threads
   (sys_thread.c) may be running on other CPUs too, so tlb_user_flush
   sends those the IPI instead (tlb_flush_other). */

#define MAX_PCIDS 4096
static bool have_pcid;
static bool pcid_used[MAX_PCIDS];
static uint32_t pcid_gen[MAX_PCIDS];                /* bumped when its entries go stale */
static uint32_t pcid_seen[MAX_CPUS][MAX_PCIDS];     /* the generation each CPU has */
static struct lock pcid_lock;
LOCK_STATS(pcid, &pcid_lock, "pcids");

/* Counters for the tlb command. */
static uint64_t loads_kept, loads_flushed;
static uint64_t user_flushes, user_pages, lazy_cpus, broadcast_ipis;

void tlb_init_cpu(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= CR4_PGE;                                 /* every x86-64 CPU has it */
    /* CR4.PCIDE may only be set while CR3's PCID bits are 0: they are. */
    if (ecx & (1u << 17)) cr4 |= CR4_PCIDE;
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4) : "memory");
    have_pcid = (cr4 & CR4_PCIDE) != 0;
}

bool tlb_have_pcid(void) {
    return have_pcid;
}

int pcid_alloc(void) {
    lock_acquire(&pcid_lock);
    int found = -1;
    for (int p = 1; p < MAX_PCIDS; p++) {           /* PCID 0 is the kernel's */
        if (!pcid_used[p]) {
            pcid_used[p] = true;
            found = p;
            break;
        }
    }
    lock_release(&pcid_lock);
    return found;
}

void pcid_free(int pcid) {
    lock_acquire(&pcid_lock);
    /* Its entries are stale for whoever gets the PCID next. */
    __atomic_fetch_add(&pcid_gen[pcid], 1, __ATOMIC_RELEASE);
    pcid_used[pcid] = false;
    lock_release(&pcid_lock);
}

void tlb_switch_to(struct thread *next) {
    struct cpu *c = cpu_current();
    uint64_t space = next->address_space ? next->address_space : vmm_kernel_space();
    if (next->address_space) {
        /* From now on this CPU's TLB may hold the program's entries. */
        __atomic_fetch_or(&thread_process(next)->tlb_cpus, 1ull << c->index, __ATOMIC_RELAXED);
    }
    int p = have_pcid ? next->pcid : 0;
    uint64_t cr3 = space | p;                       /* the PCID goes in bits 0-11 */
    uint64_t loaded;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(loaded));
    if (loaded == cr3) return;                      /* already loaded */

    if (have_pcid) {
        uint32_t gen = __atomic_load_n(&pcid_gen[p], __ATOMIC_ACQUIRE);
        if (pcid_seen[c->index][p] == gen) {
            cr3 |= CR3_NOFLUSH;                     /* its entries here are still good */
        } else {
            pcid_seen[c->index][p] = gen;           /* stale: drop them as we load it */
        }
    }
    if (cr3 & CR3_NOFLUSH) loads_kept++;            /* per-CPU races: only statistics */
    else loads_flushed++;
    __asm__ volatile ("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

void tlb_user_flush(struct thread *t, uint64_t start, uint64_t end) {
    t = thread_process(t);                          /* its TLB facts are its process's */
    if (__atomic_load_n(&t->extra_threads, __ATOMIC_SEQ_CST) > 0) {
        /* A program with threads: other CPUs may be running it right
           now, with its entries in their TLBs. They need the IPI. */
        tlb_flush_other(t, start, end);
        user_flushes++;
        user_pages += (end - start) / PAGE_SIZE;
        return;
    }
    uint64_t flags = interrupts_off();              /* stay on this CPU */
    struct cpu *c = cpu_current();
    /* Here, where the address space is loaded: invlpg works on the
       current PCID. For many pages (fork makes a whole address space
       read-only), reloading CR3 drops them all at once: without the
       "keep" bit, it flushes every non-global entry of this PCID. */
    if ((end - start) / PAGE_SIZE > 64) {
        uint64_t cr3;
        __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
        __asm__ volatile ("mov %0, %%cr3" : : "r"(cr3 & ~(1ull << 63)) : "memory");
    } else {
        for (uint64_t page = start; page < end; page += PAGE_SIZE) {
            __asm__ volatile ("invlpg (%0)" : : "r"(page) : "memory");
        }
    }
    /* Elsewhere: the other CPUs that ran it may still hold its entries. */
    uint64_t others = __atomic_load_n(&t->tlb_cpus, __ATOMIC_RELAXED) & ~(1ull << c->index);
    if (have_pcid && others) {
        uint32_t gen = __atomic_add_fetch(&pcid_gen[t->pcid], 1, __ATOMIC_RELEASE);
        pcid_seen[c->index][t->pcid] = gen;         /* we have just flushed */
    }
    /* Without PCIDs, a CPU that switched away already dropped them. */
    __atomic_store_n(&t->tlb_cpus, 1ull << c->index, __ATOMIC_RELAXED);
    user_flushes++;
    user_pages += (end - start) / PAGE_SIZE;
    if (have_pcid) lazy_cpus += __builtin_popcountll(others);
    broadcast_ipis += cpu_count - 1;                /* what step 38's way would send */
    interrupts_restore(flags);
}

void tlb_flush_other(struct thread *t, uint64_t start, uint64_t end) {
    t = thread_process(t);
    /* CPUs that ran it before keep its entries under its PCID: a new
       generation makes them drop them when they load it again. One that
       runs it now gets the shootdown (its current PCID is t's). */
    if (have_pcid && t->pcid) __atomic_add_fetch(&pcid_gen[t->pcid], 1, __ATOMIC_RELEASE);
    tlb_shootdown(start, end);
}

void tlb_stats(void) {
    kprintf("PCIDs: %s. Kernel pages are global.\n", have_pcid ? "on" : "not supported by this CPU");
    kprintf("CR3 loads: %lu kept the TLB, %lu flushed it\n", loads_kept, loads_flushed);
    kprintf("Programs gave back memory %lu times (%lu pages), one flush each\n",
            user_flushes, user_pages);
    kprintf("IPIs sent for that: 0. CPUs left to flush lazily: %lu. "
            "Broadcast shootdowns would have sent %lu IPIs.\n", lazy_cpus, broadcast_ipis);
}
