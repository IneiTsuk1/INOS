#pragma once
#include <stdbool.h>
#include <stdint.h>

struct interrupt_frame;

/* Read or write a model-specific register of this CPU that it may not have, or
   may not take this value for: false then, and nothing happened (msr.asm). For
   registers that are always there, or that CPUID promises, plain rdmsr and
   wrmsr do. Interrupts may be on, but the caller must stay on this CPU. */
bool msr_read_try(uint32_t msr, uint64_t *value);
bool msr_write_try(uint32_t msr, uint64_t value);

/* A general protection fault: was it one of those two? Then it is dealt with. */
bool msr_fault(struct interrupt_frame *frame);
