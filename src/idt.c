#include <stdint.h>
#include "idt.h"
#include "fpu.h"
#include "signal.h"
#include "mmap.h"
#include "profile.h"
#include "gdt.h"
#include "print.h"
#include "panic.h"
#include "random.h"
#include "backtrace.h"
#include "irq.h"
#include "thread.h"
#include "trace.h"
#include "syscall.h"
#include "cpu.h"
#include "msr.h"
#include "nmi.h"
#include "lapic.h"
#include "smpcall.h"
#include "protect.h"
#include "user.h"
#include "kstack.h"
#include "edu.h"
#include "msix.h"
#include "msi.h"

/* One IDT entry: where a handler is and how to call it. 16 bytes. */
struct __attribute__((packed)) idt_entry {
    uint16_t offset_low;     /* handler address, bits 0-15                    */
    uint16_t selector;       /* code segment to run it in                     */
    uint8_t  ist;            /* interrupt stack table slot, 0 = don't switch  */
    uint8_t  type_attr;      /* present, privilege level and gate type        */
    uint16_t offset_mid;     /* bits 16-31                                    */
    uint32_t offset_high;    /* bits 32-63                                    */
    uint32_t reserved;
};
_Static_assert(sizeof(struct idt_entry) == 16, "IDT entries are 16 bytes");

struct __attribute__((packed)) idt_pointer {
    uint16_t limit;
    uint64_t base;
};

#define INTERRUPT_GATE 0x8E  /* present, ring 0, interrupts off in the handler */
#define SYSCALL_GATE   0xEE  /* the same, but user mode (ring 3) may use int on it */

static struct idt_entry idt[256];

/* The 48 stub addresses from interrupts.asm. */
extern uint64_t interrupt_stubs[48];
extern char stub_128[];          /* the system call entry */
extern char stub_48[], stub_49[], stub_50[], stub_51[], stub_255[];   /* from the local APIC */
extern char stub_52[], stub_53[], stub_54[], stub_55[];                 /* MSI-X (step 42) */
extern uint64_t msi_stubs[MSI_POOL_SIZE];                                /* drivers' MSIs (msi.h) */
extern char nmi_entry[];          /* NMIs, with a paranoid entry (step 45, nmi.asm) */
extern char debug_entry[], machine_check_entry[];   /* the same for vectors 1 and 18 */

static const char *exception_names[32] = {
    "Divide error", "Debug", "Non-maskable interrupt", "Breakpoint",
    "Overflow", "Bound range exceeded", "Invalid opcode", "Device not available",
    "Double fault", "Coprocessor segment overrun", "Invalid TSS", "Segment not present",
    "Stack-segment fault", "General protection fault", "Page fault", "Reserved",
    "x87 floating-point error", "Alignment check", "Machine check", "SIMD floating-point error",
    "Virtualization exception", "Control protection exception", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Hypervisor injection exception", "VMM communication exception", "Security exception", "Reserved",
};

static void idt_set(int vector, uint64_t handler, uint8_t ist, uint8_t type) {
    idt[vector] = (struct idt_entry){
        .offset_low  = handler & 0xFFFF,
        .selector    = KERNEL_CODE,
        .ist         = ist,
        .type_attr   = type,
        .offset_mid  = (handler >> 16) & 0xFFFF,
        .offset_high = handler >> 32,
        .reserved    = 0,
    };
}

void idt_init(void) {
    /* Double faults (vector 8) switch to IST 1: a separate stack, in case
       the normal stack is broken. Each CPU's TSS has its own (gdt.c). */
    for (int vector = 0; vector < 48; vector++) {
        uint8_t ist = (vector == 8) ? 1 : 0;   /* double fault: use IST 1 */
        idt_set(vector, interrupt_stubs[vector], ist, INTERRUPT_GATE);
    }
    /* NMIs (vector 2) get their own entry and their own stack, IST 2:
       one can arrive while the kernel stack is not set up yet (step 45). */
    idt_set(2, (uint64_t)nmi_entry, 2, INTERRUPT_GATE);
    idt_set(1, (uint64_t)debug_entry, 3, INTERRUPT_GATE);            /* IST 3 */
    idt_set(18, (uint64_t)machine_check_entry, 4, INTERRUPT_GATE);   /* IST 4 */
    idt_set(LAPIC_TIMER_VECTOR, (uint64_t)stub_48, 0, INTERRUPT_GATE);
    idt_set(IPI_VECTOR, (uint64_t)stub_49, 0, INTERRUPT_GATE);
    idt_set(CALL_VECTOR, (uint64_t)stub_50, 0, INTERRUPT_GATE);
    idt_set(MSI_VECTOR, (uint64_t)stub_51, 0, INTERRUPT_GATE);
    char *msix_stubs[MSIX_QUEUES] = { stub_52, stub_53, stub_54, stub_55 };
    for (int q = 0; q < MSIX_QUEUES; q++) {
        idt_set(MSIX_VECTOR_FIRST + q, (uint64_t)msix_stubs[q], 0, INTERRUPT_GATE);
    }
    for (int i = 0; i < MSI_POOL_SIZE; i++) idt_set(MSI_POOL_FIRST + i, msi_stubs[i], 0, INTERRUPT_GATE);
    idt_set(SPURIOUS_VECTOR, (uint64_t)stub_255, 0, INTERRUPT_GATE);
    idt_set(0x80, (uint64_t)stub_128, 0, SYSCALL_GATE);   /* system calls */
    idt_set(3, interrupt_stubs[3], 0, SYSCALL_GATE);      /* int3: a program may have breakpoints */
    idt_load();
}

void idt_load(void) {
    /* All CPUs share one IDT: the same handlers work on every CPU. */
    struct idt_pointer pointer = { sizeof(idt) - 1, (uint64_t)idt };
    __asm__ volatile ("lidt %0" : : "m"(pointer));
}

static uint64_t kernel_faults;

void idt_count_kernel_fault(void) {
    __atomic_add_fetch(&kernel_faults, 1, __ATOMIC_RELAXED);
}

uint64_t idt_kernel_faults(void) {
    return __atomic_load_n(&kernel_faults, __ATOMIC_RELAXED);
}

const char *idt_exception_name(uint64_t vector) {
    return vector < 32 ? exception_names[vector] : "an interrupt";
}

/* The address a page fault was about. (A double fault, 8, comes from one on
   a stack's guard page.) */
static inline uint64_t read_cr2(void) {
    uint64_t cr2;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
    return cr2;
}

static void dispatch(struct interrupt_frame *frame);

/* The two instructions in msr.asm that may fault, and where they go on then. */
extern const char msr_read_access[], msr_write_access[], msr_try_fault[];

bool msr_fault(struct interrupt_frame *frame) {
    if (frame->rip != (uint64_t)msr_read_access && frame->rip != (uint64_t)msr_write_access) return false;
    frame->rip = (uint64_t)msr_try_fault;
    return true;
}

/* Called by common_stub in interrupts.asm for every interrupt. On the way
   back to a user program, run its signal handler first if a signal waits
   (signal.c): Ctrl+C reaches a program that never makes a system call.
   (No canary: it is read through GS, which is checked here first.) */
__attribute__((no_stack_protector)) void interrupt_dispatch(struct interrupt_frame *frame) {
    if (frame->vector < 32 && (frame->cs & 3) == 0 && (panic_started() || !panic_gs_valid())) {
        panic_exception(frame, read_cr2());
    }
    if (frame->vector == 13 && msr_fault(frame)) return;
    bool program = (frame->cs & 3) == 3;
    if (program) thread_current()->user_frame = frame;
    dispatch(frame);
    if (program && frame->vector != 0x80) {
        thread_check_limits();
        signal_deliver(frame);
        trace_leave(frame, false);
    }
}

/* Where the kernel was, for a bug that ends only its thread. */
static void print_trace(const struct interrupt_frame *frame) {
    struct backtrace trace;
    backtrace_from(&trace, frame->rip, frame->rsp, frame->rbp);
    kprintf_error("[kernel] the bug is here:\n");
    backtrace_print(&trace, kprintf_error);
}

static void dispatch(struct interrupt_frame *frame) {
    /* Close the SMAP window (step 39). An interrupt does not clear the AC
       flag, and a user program can set AC itself before int 0x80: without
       this, SMAP would be off for its whole system call. The interrupted
       code gets its own AC back from the frame when iretq returns. */
    user_access_end();
    cpu_current()->interrupts++;    /* only this CPU writes its own counter */
    if (frame->vector >= 32 && frame->vector != 0x80) random_interrupt(frame->vector);
    /* Vectors 32-47 are hardware interrupts, not errors. */
    if (frame->vector >= 32 && frame->vector < 48) {
        irq_dispatch(frame->vector - 32);
        thread_preempt();       /* time slice used up? run another thread */
        return;
    }

    /* The local APIC's own interrupts (step 33). A spurious interrupt must
       NOT get an EOI: the APIC did not count it as in service. */
    if (frame->vector == LAPIC_TIMER_VECTOR) {
        profile_tick(frame);    /* where was this CPU? (prof) */
        lapic_timer_tick();
        thread_preempt();       /* this CPU's time slice used up? */
        return;
    }
    if (frame->vector == IPI_VECTOR) {
        ipi_received();
        thread_preempt();       /* run the thread we were woken for */
        return;
    }
    if (frame->vector == MSI_VECTOR) {
        edu_interrupt();        /* a device's MSI (step 42) */
        lapic_eoi();            /* an MSI is ended at the local APIC too */
        thread_preempt();
        return;
    }
    if (frame->vector >= MSIX_VECTOR_FIRST && frame->vector < MSIX_VECTOR_FIRST + MSIX_QUEUES) {
        msix_interrupt(frame->vector - MSIX_VECTOR_FIRST);  /* step 42 */
        lapic_eoi();
        thread_preempt();
        return;
    }
    if (frame->vector >= MSI_POOL_FIRST && frame->vector < MSI_POOL_FIRST + MSI_POOL_SIZE) {
        msi_dispatch((int)(frame->vector - MSI_POOL_FIRST));    /* a disk, or another driver */
        lapic_eoi();
        thread_preempt();
        return;
    }
    if (frame->vector == CALL_VECTOR) {
        smp_call_poll();        /* run what the other CPU asked for (step 38) */
        lapic_eoi();
        return;
    }
    if (frame->vector == SPURIOUS_VECTOR) return;

    /* int 0x80: a user program asking the kernel for something. */
    if (frame->vector == 0x80) {
        syscall_dispatch(frame);
        return;
    }

    /* Read once, before anything can sleep: another thread's fault on this
       CPU changes it. */
    uint64_t cr2 = frame->vector == 14 || frame->vector == 8 ? read_cr2() : 0;

    /* A page fault on a page that is promised but not there yet (demand
       paging), or a write to a copy-on-write page after fork (mmap.c):
       map or copy it, and the instruction runs again. A present page
       only for a fault from user mode (bit 2): the kernel checks a user
       buffer before it writes there, so its own fault on one is a bug
       (SMAP), reported below. */
    if (frame->vector == 14 && (!(frame->error_code & 1) || (frame->error_code & 4))) {
        if (vm_fault(cr2, frame->error_code & 2, !(frame->error_code & 1))) return;
        /* No memory for the page it needs: the program cannot go on, and
           a handler could not run either (it would need memory too). End
           it with SIGKILL, as Linux's out-of-memory killer does. */
        struct thread *t = process_current();  /* its memory: its process's */
        if ((frame->cs & 3) == 3 && t->out_of_memory) {
            kprintf_error("\n[user] thread %d (%s): out of memory at %p (it needed a page at %p, "
                          "and %lu KiB are mapped for it)\n", t->id, t->name, (void *)frame->rip,
                          (void *)cr2, t->resident_pages * 4);
            exit_program_signal(SIGKILL);
        }
    }

    /* Device not available: a program's first floating-point instruction
       (item 66). It gets a clean state and the instruction runs again. */
    if (frame->vector == 7 && fpu_trap((frame->cs & 3) == 3)) return;

    /* A debug exception in user mode: a debugger's single step, or the
       program set the trap flag itself. */
    if (frame->vector == 1 && (frame->cs & 3) == 3) {
        debug_from_program(frame);
        trace_stepped(frame);
        return;
    }
    if (frame->vector == 3 && (frame->cs & 3) == 3 && trace_breakpoint(frame)) return;

    /* An exception in user mode is the program's fault, not the kernel's:
       report it and end that thread, but keep the kernel running. */
    if ((frame->cs & 3) == 3) {
        /* POSIX: the fault is a signal. If the program handles it, its
           handler runs on the way back (interrupt_dispatch). */
        int sig = frame->vector == 0 || frame->vector == 16 || frame->vector == 19 ? SIGFPE :
                  frame->vector == 6 ? SIGILL :
                  frame->vector == 3 || frame->vector == 1 ? SIGTRAP : SIGSEGV;
        if (trace_fault(sig, cr2)) return;
        if (signal_fault(sig)) return;
        /* As errors: if the program's output goes into a pipe, this
           message should still reach the screen. */
        if (frame->vector == 14 && vm_is_stack_guard(thread_current(), cr2)) {
            kprintf_error("\n[user] thread %d: stack overflow at %p: it ran past the bottom of "
                          "its %d KiB stack (touched %p)\n", thread_current()->id,
                          (void *)frame->rip, USER_STACK_SIZE / 1024, (void *)cr2);
        } else {
            kprintf_error("\n[user] thread %d: %s at %p (error code 0x%lx)\n",
                    thread_current()->id, exception_names[frame->vector],
                    (void *)frame->rip, frame->error_code);
            if (frame->vector == 14) kprintf_error("[user] it touched %p\n", (void *)cr2);
        }
        kprintf_error("[user] ending the thread.\n");
        exit_program_signal(sig);
    }

    /* A page fault in the kernel on a user address (step 39): SMEP or SMAP
       caught a kernel bug, in a system call made by the program running now.
       End that program instead of the whole kernel, as Linux does with an
       "oops". Not if it holds a mutex: other threads would wait for it
       forever. (Linux cannot be sure either, so after an oops it marks
       itself "tainted": something may be left half done.) */
    if (frame->vector == 14) {
        struct thread *t = thread_current();
        if (cr2 < USER_SPACE_END && t->address_space != 0 && t->mutexes_held == 0) {
            const char *what =
                (frame->error_code & 0x10) ? "SMEP stopped the kernel running user code" :
                (frame->error_code & 0x01) ? "SMAP stopped the kernel touching user memory" :
                                             "the kernel touched an unmapped user address";
            kprintf_error("\n[kernel] thread %d: %s at %p\n", t->id, what, (void *)cr2);
            print_trace(frame);
            kprintf_error("[kernel] ending the thread.\n");
            idt_count_kernel_fault();
            thread_exit();
        }
    }

    /* A double fault on a guard page (step 40): a kernel thread ran off the
       bottom of its stack. Touching the guard page caused a page fault, but
       the CPU could not push the page fault's frame onto the full stack, so
       it gave up and raised a double fault instead, which runs on its own
       known-good stack (IST 1). CR2 still holds the guard page address.
       Linux stops the whole machine here; we end the thread, so that the
       demo can carry on. */
    if (frame->vector == 8) {
        struct thread *t = thread_current();
        if (kstack_guards(t->stack, cr2) && t->mutexes_held == 0) {
            kprintf_error("\n[kernel] thread %d (%s): kernel stack overflow, it touched the guard page at %p\n",
                          t->id, t->name, (void *)cr2);
            print_trace(frame);
            kprintf_error("[kernel] ending the thread.\n");
            idt_count_kernel_fault();
            thread_exit();
        }
    }

    /* A breakpoint (the int3 instruction) is harmless: report it and carry on. */
    if (frame->vector == 3) {
        /* Not inside an NMI handler, though: printing takes a lock, which
           the code the NMI interrupted may hold (step 45). */
        if (cpu_current()->in_nmi) return;
        kprintf("Breakpoint at %p, continuing.\n", (void *)frame->rip);
        return;
    }

    panic_exception(frame, cr2);
}
