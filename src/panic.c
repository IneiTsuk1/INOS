#include <stddef.h>
#include "panic.h"
#include "backtrace.h"
#include "cmdline.h"
#include "console.h"
#include "cpu.h"
#include "gdt.h"
#include "kstack.h"
#include "klog.h"
#include "lapic.h"
#include "nmi.h"
#include "power.h"
#include "print.h"
#include "serial.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"
#include "vmm.h"

/* No stack canaries in this file: they are read through GS, which may be what
   is broken. */
#pragma clang attribute push(__attribute__((no_stack_protector)), apply_to = function)

/* The report's parts, in order. One that faults is given up. */
enum part {
    PART_STOP_CPUS, PART_SCREEN, PART_REASON, PART_WHERE, PART_REGISTERS, PART_BACKTRACE,
    PART_OTHER_CPUS, PART_LOG, PART_END,
};

#define LOG_LINES    20
#define LOG_WIDTH    120
#define MAX_FAULTS   16
#define STOP_WAIT_MS 500        /* an NMI cannot be held off, but a busy host may be slow */
#define GUESSED_TSC_PER_MS 3000000ull   /* before it is measured */

static volatile int owner = -1;         /* the CPU whose panic this is */
static enum part part;
static bool reporting;                  /* report() has begun, on our own stack */
static int faults;                      /* in the report itself */
static bool plain_names;                /* a name faulted: print addresses only */
static bool gs_was_broken, have_registers;
static uint64_t gs_before;
static char reason[256];
static struct interrupt_frame registers;
static uint64_t cr0, cr2, cr3, cr4;

/* What every other CPU was doing when it was stopped. */
static struct stopped_cpu {
    volatile bool panicking;            /* it will fill this in itself */
    volatile bool done;
    bool exception;                     /* or it called panic(), or an NMI stopped it */
    struct interrupt_frame registers;
    char reason[96];                    /* it panicked as well: why */
} stopped_cpus[MAX_CPUS];

static uint8_t stack[16384] __attribute__((aligned(16)));

/* ---- Printing without kprintf ---------------------------------------------- */

static void put(char c) {
    serial_panic_putc(c);
    console_panic_putc(c);
}

__attribute__((format(printf, 1, 2))) static void say(const char *format, ...) {
    va_list args;
    va_start(args, format);
    print_format(put, format, args);
    va_end(args);
}

/* The same into a buffer. Only one CPU's text is made at a time. */
static struct lock text_lock;
static char *text_at, *text_limit;

static void put_text(char c) {
    if (text_at < text_limit) *text_at++ = c;
    *text_at = '\0';
}

static void make_text(char *out, size_t size, const char *format, va_list args) {
    /* Not spin_lock: it would answer other CPUs' calls. If the holder was
       stopped meanwhile, go on without it. */
    for (int i = 0; i < 1000000 && __atomic_exchange_n(&text_lock.locked, 1, __ATOMIC_ACQUIRE); i++) {
        __asm__ volatile ("pause");
    }
    text_at = out;
    text_limit = out + size - 1;
    *out = '\0';
    print_format(put_text, format, args);
    __atomic_store_n(&text_lock.locked, 0, __ATOMIC_RELEASE);
}

/* ---- Who and where ---------------------------------------------------------- */

static uint64_t read_msr(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

#define MSR_GS_BASE 0xC0000101

bool panic_gs_valid(void) {
    uint64_t offset = read_msr(MSR_GS_BASE) - (uint64_t)cpus;       /* huge if it is below */
    return offset < sizeof(cpus) && offset % sizeof(cpus[0]) == 0;
}

/* Which CPU is this? From its local APIC ID, which nothing can overwrite. */
static int this_cpu(void) {
    uint32_t id = cpu_apic_id();
    for (int i = 0; i < cpu_count && i < MAX_CPUS; i++) {
        if (cpus[i].lapic_id == id) return i;
    }
    return 0;                           /* early in the boot: there is one */
}

bool panic_started(void) {
    return __atomic_load_n(&owner, __ATOMIC_ACQUIRE) >= 0;
}

__attribute__((noreturn)) static void halt_forever(void) {
    for (;;) __asm__ volatile ("cli; hlt");
}

/* ---- The parts of the report ------------------------------------------------ */

static const char *flag(uint64_t value, uint64_t bit, const char *yes, const char *no) {
    return value & bit ? yes : no;
}

static void stop_cpus(void) {
    int me = owner;
    for (int i = 0; i < cpu_count && i < MAX_CPUS; i++) {
        if (i != me && cpus[i].online) lapic_send_nmi_now(cpus[i].lapic_id);
    }
    uint64_t start = tsc_now(), limit = STOP_WAIT_MS * (tsc_per_ms ? tsc_per_ms : GUESSED_TSC_PER_MS);
    while (tsc_now() - start < limit) {
        bool all = true;
        for (int i = 0; i < cpu_count && i < MAX_CPUS; i++) {
            if (i != me && cpus[i].online && !__atomic_load_n(&stopped_cpus[i].done, __ATOMIC_ACQUIRE)) all = false;
        }
        if (all) break;
        __asm__ volatile ("pause");
    }
}

#define LINE "================================================================\n"

static void say_reason(void) {
    say("\n" LINE "                       INOS KERNEL PANIC\n" LINE);
    say("Reason:  %s\n", reason);
}

/* Copy something that may not be there any more. */
static bool copy(void *out, const void *from, size_t size) {
    for (uint64_t word = (uint64_t)from & ~7ull; word < (uint64_t)from + size; word += 8) {
        if (!vmm_readable(word)) return false;
    }
    memcpy(out, from, size);
    return true;
}

#define READ(pointer, field, out) copy((out), &(pointer)->field, sizeof((pointer)->field))

static void say_name(const struct thread *t) {
    char name[sizeof(t->name) + 1] = "";
    if (!READ(t, name, name)) return;
    for (char *c = name; *c; c++) {
        if (*c < ' ' || *c > '~') *c = '?';
    }
    say(" (%s)", name);
}

/* "47 (name)", or that there is none. */
static void say_thread(int cpu) {
    const struct thread *t = cpus[cpu].current;
    int id;
    if (t == NULL) say("none yet");
    else if (!READ(t, id, &id)) say("its record at %p cannot be read", (const void *)t);
    else if (t == cpus[cpu].idle) say("idle");
    else {
        say("%d", id);
        say_name(t);
    }
}

static void say_process(int cpu) {
    const struct thread *t = cpus[cpu].current;
    struct thread *first;
    uint64_t space;
    int id;
    if (t == NULL || !READ(t, owner, &first)) return;
    if (first) t = first;
    if (!READ(t, address_space, &space) || !READ(t, id, &id)) return;
    say("Process: ");
    if (space == 0) {
        say("none, it is the kernel's own thread\n");
        return;
    }
    say("%d", id);
    say_name(t);
    say("\n");
}

static void say_where(void) {
    say("CPU:     %d of %d\n", owner, cpu_count);
    say("Thread:  ");
    say_thread(owner);
    say("\n");
    say_process(owner);
    if (gs_was_broken) say("GS:      was broken (%p): no CPU's record is there\n", (void *)gs_before);
}

static void say_registers(void) {
    const struct interrupt_frame *r = &registers;
    say("\nRIP %016lx  RSP %016lx  RFLAGS %08lx\n", r->rip, r->rsp, r->rflags);
    if (have_registers) {
        say("RAX %016lx  RBX %016lx  RCX %016lx  RDX %016lx\n", r->rax, r->rbx, r->rcx, r->rdx);
        say("RSI %016lx  RDI %016lx  RBP %016lx  R8  %016lx\n", r->rsi, r->rdi, r->rbp, r->r8);
        say("R9  %016lx  R10 %016lx  R11 %016lx  R12 %016lx\n", r->r9, r->r10, r->r11, r->r12);
        say("R13 %016lx  R14 %016lx  R15 %016lx  Error code %lx\n", r->r13, r->r14, r->r15, r->error_code);
    } else {
        say("RBP %016lx  (the kernel stopped itself here: no exception saved the rest)\n", r->rbp);
    }
    say("CR0 %016lx  CR2 %016lx  CR3 %016lx  CR4 %016lx\n", cr0, cr2, cr3, cr4);
}

/* After an exception RIP is where the code was, after a call of panic() it is
   where that returns to. */
static void take_trace(struct backtrace *b, const struct interrupt_frame *r, bool called) {
    if (called) backtrace_from_call(b, r->rip, r->rbp);
    else backtrace_from(b, r->rip, r->rsp, r->rbp);
}

static void say_backtrace(void) {
    static struct backtrace trace;
    take_trace(&trace, &registers, !have_registers);
    say("\nBacktrace (the kernel is %lu KiB above its link address):\n", vmm_kernel_slide() / 1024);
    if (plain_names) backtrace_print_plain(&trace, say);
    else backtrace_print(&trace, say);
}

static void say_other_cpus(void) {
    if (cpu_count < 2) return;
    say("\nOther CPUs:\n");
    for (int i = 0; i < cpu_count && i < MAX_CPUS; i++) {
        const struct stopped_cpu *s = &stopped_cpus[i];
        if (i == owner || !cpus[i].online) continue;
        say("  CPU %d: ", i);
        if (!s->done) {
            say("did not stop\n");
            continue;
        }
        say("stopped, thread ");
        say_thread(i);
        if ((s->registers.cs & 3) == 3) {
            say(", in the program at %p\n", (void *)s->registers.rip);
            continue;
        }
        if (s->reason[0]) say(", panicked too: %s", s->reason);
        else if (s->registers.vector != 2) say(", at exception %lu", s->registers.vector);
        struct backtrace b;
        take_trace(&b, &s->registers, s->reason[0] && !s->exception);
        if (b.count > 2) {                      /* the first two say enough here */
            b.count = 2;
            b.more = false;
        }
        say("\n");
        if (plain_names) backtrace_print_plain(&b, say);
        else backtrace_print(&b, say);
    }
}

static void say_log(void) {
    int lines = console_panic_rows_left();
    lines = lines < 0 || lines > LOG_LINES + 2 ? LOG_LINES : lines - 2;     /* the newest must fit */
    if (lines < 5) lines = 5;
    say("\nThe last messages before it:\n");
    klog_tail(lines, LOG_WIDTH, put);
}

static void say_end(void) {
    console_panic_end();
    say(LINE "System halted.\n");
}

/* The panic command's way to break the report itself: these parts fault, once. */
static uint32_t broken_parts;

void panic_break_report(void) {
    broken_parts = 1u << PART_WHERE | 1u << PART_BACKTRACE;
}

__attribute__((noreturn)) static void report(void) {
    static void (*const parts[])(void) = {
        [PART_STOP_CPUS] = stop_cpus, [PART_SCREEN] = console_panic_start,
        [PART_REASON] = say_reason, [PART_WHERE] = say_where,
        [PART_REGISTERS] = say_registers, [PART_BACKTRACE] = say_backtrace,
        [PART_OTHER_CPUS] = say_other_cpus, [PART_LOG] = say_log, [PART_END] = say_end,
    };
    reporting = true;
    for (; part <= PART_END; part++) {
        if (broken_parts & 1u << part) {
            broken_parts &= ~(1u << part);
            *(volatile int *)8 = 1;
        }
        parts[part]();
    }
    if (cmdline_has("selftest")) power_end_test(false);
    halt_forever();
}

__attribute__((noreturn)) static void report_on_own_stack(void);

/* A panic in the report. Go on with the next part, on what is left of the
   stack; the names in a trace get a second chance without them. */
__attribute__((noreturn)) static void report_faulted(const char *what, uint64_t where) {
    if (++faults > MAX_FAULTS) halt_forever();
    if (!reporting) report_on_own_stack();      /* while making the reason: go on with what there is */
    say("\n(this part of the report failed: %s at %p)\n", what, (void *)where);
    if ((part == PART_BACKTRACE || part == PART_OTHER_CPUS) && !plain_names) plain_names = true;
    else part++;
    report();
}

/* ---- The ways in ------------------------------------------------------------ */

/* Become the CPU whose panic it is. If another one was first, or this is one
   in the report itself, it does not come back. */
static void begin(const struct interrupt_frame *frame, bool exception, const char *format, va_list *args) {
    __asm__ volatile ("cli");
    int me = this_cpu(), nobody = -1;
    struct stopped_cpu *s = &stopped_cpus[me];
    bool again = __atomic_exchange_n(&s->panicking, true, __ATOMIC_ACQ_REL);    /* first: see panic_stop_cpu */
    if (!__atomic_compare_exchange_n(&owner, &nobody, me, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (nobody == me) {
            report_faulted(exception ? idt_exception_name(frame->vector) : format, frame->rip);
        }
        if (!again) {                   /* else making its reason faulted: what there is must do */
            s->registers = *frame;
            s->exception = exception;
            if (format) make_text(s->reason, sizeof(s->reason), format, *args);
        }
        __atomic_store_n(&s->done, true, __ATOMIC_RELEASE);
        halt_forever();
    }
    gs_before = read_msr(MSR_GS_BASE);
    if (!panic_gs_valid()) {            /* the code we call uses it */
        gs_was_broken = true;
        cpu_set_gs(&cpus[me]);
    }
    registers = *frame;
    have_registers = exception;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    if (format) make_text(reason, sizeof(reason), format, *args);
}

/* The old stack may be full, or belong to someone else. */
__attribute__((noreturn)) static void report_on_own_stack(void) {
    __asm__ volatile ("mov %0, %%rsp; xor %%ebp, %%ebp; call *%1; ud2"
                      : : "r"(stack + sizeof(stack)), "r"(report));
    __builtin_unreachable();
}

__attribute__((noinline)) void panic(const char *format, ...) {
    const uint64_t *frame = __builtin_frame_address(0);
    struct interrupt_frame here = {
        .rip = frame[1], .rsp = (uint64_t)(frame + 2), .rbp = frame[0], .cs = KERNEL_CODE, .vector = 2,
    };
    __asm__ volatile ("pushfq; pop %0" : "=r"(here.rflags));
    va_list args;
    va_start(args, format);
    begin(&here, false, format, &args);
    va_end(args);
    report_on_own_stack();
}

void panic_with(const struct interrupt_frame *frame, const char *format, ...) {
    va_list args;
    va_start(args, format);
    begin(frame, true, format, &args);
    va_end(args);
    report_on_own_stack();
}

/* "page fault" says little: what did the kernel try to do? */
__attribute__((noreturn)) static void page_fault_panic(const struct interrupt_frame *f, uint64_t address) {
    uint64_t code = f->error_code;
    const char *verb = code & 0x10 ? "ran code at" : flag(code, 2, "wrote to", "read");
    const char *why = code & 8 ? "a page table entry with a reserved bit set"
                    : !(code & 1) ? "not mapped"
                    : address >> 63 ? flag(code, 0x10, "not executable", "read-only")
                    : flag(code, 0x10, "a program's memory (SMEP)", "a program's memory (SMAP)");
    panic_with(f, "Page fault: the kernel %s %p, which is %s", verb, (void *)address, why);
}

void panic_exception(const struct interrupt_frame *frame, uint64_t address) {
    if (panic_started()) {
        /* In the report itself, or on a CPU that is about to be stopped, whose
           fault may be an ordinary one. */
        begin(frame, true, NULL, NULL);
        halt_forever();
    }
    if (frame->vector == 14) page_fault_panic(frame, address);
    if (frame->vector == 8 && kstack_is_guard(address)) {
        panic_with(frame, "Kernel stack overflow: it touched the guard page at %p", (void *)address);
    }
    panic_with(frame, "%s (exception %lu)", idt_exception_name(frame->vector), frame->vector);
}

void panic_stop_cpu(const struct nmi_frame *frame) {
    int me = this_cpu();
    if (me == owner) return;
    struct stopped_cpu *s = &stopped_cpus[me];
    if (s->panicking) return;           /* it is writing down why, and stops by itself */
    if (!s->done) {
        nmi_frame_convert(frame, 2, &s->registers);
        __atomic_store_n(&s->done, true, __ATOMIC_RELEASE);
    }
    halt_forever();
}

#pragma clang attribute pop
