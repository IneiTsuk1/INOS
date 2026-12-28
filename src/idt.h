#pragma once
#include <stdint.h>

/* Everything the stubs in interrupts.asm saved, in memory order.
   The last thing pushed (r15) is at the lowest address, so it comes first. */
struct interrupt_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;          /* pushed by our stub         */
    uint64_t rip, cs, rflags, rsp, ss;    /* pushed by the CPU itself   */
};

/* "Page fault" and so on, for vectors 0 to 31. */
const char *idt_exception_name(uint64_t vector);

/* Fill in the IDT and load it on this CPU. */
void idt_init(void);

/* Load the IDT that idt_init made, on another CPU (step 32). */
void idt_load(void);

/* How often the kernel itself did something wrong in a system call, and ended
   only the program that made it: /proc/stat shows it, so that a test (fuzz)
   notices a kernel bug that did not stop the machine. */
void idt_count_kernel_fault(void);
uint64_t idt_kernel_faults(void);
