#pragma once
#include <stdbool.h>
#include <stdint.h>

struct thread;

/* After changing or removing kernel mappings for [start, end), make every
   CPU forget them: flush this CPU's TLB, then ask the others (step 38). */
void tlb_shootdown(uint64_t start, uint64_t end);

/* How many shootdowns have been sent. */
uint64_t tlb_shootdown_count(void);

/* Step 44: switch on global pages (CR4.PGE) and, if the CPU has them,
   PCIDs (CR4.PCIDE) on the CPU running this. Call on every CPU. */
void tlb_init_cpu(void);
bool tlb_have_pcid(void);

/* A PCID (process-context identifier, 1-4095) for a new address space,
   or -1 if all are in use; and give one back when it has ended. */
int pcid_alloc(void);
void pcid_free(int pcid);

/* Load `next`'s address space on this CPU, keeping its TLB entries if
   they are still good. Called by schedule(). */
void tlb_switch_to(struct thread *next);

/* The running program `t` has unmapped user pages [start, end): flush
   them here, and make every other CPU that may have them drop them before
   it runs `t` again. Batched: one call for all the pages. */
void tlb_user_flush(struct thread *t, uint64_t start, uint64_t end);

/* Print what the TLB code has done. */
void tlb_stats(void);

/* Flush [start, end) of another thread's address space, wherever it may
   be cached: it may be running on another CPU right now (swap). */
void tlb_flush_other(struct thread *t, uint64_t start, uint64_t end);
