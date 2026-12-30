#include <stddef.h>
#include "backtrace.h"
#include "idt.h"
#include "ksyms.h"
#include "nmi.h"
#include "vmm.h"

#define MAX_DEPTH 1024                  /* a chain that goes round in circles ends too */

/* Where the entry stubs' calls into C return to. The registers they saved
   start right above that return address. */
extern char common_return[]        __asm__("common_stub.return");
extern char syscall_return[]       __asm__("syscall_entry.return");
extern char nmi_return[]           __asm__("nmi_entry.return");
extern char debug_return[]         __asm__("debug_in_kernel.return");
extern char machine_check_return[] __asm__("machine_check_entry.return");

static bool read_word(uint64_t address, uint64_t *value) {
    if (!vmm_readable(address)) return false;
    *value = *(const volatile uint64_t *)address;
    return true;
}

/* False when it is full. */
static bool add(struct backtrace *b, uint64_t address, enum trace_kind kind, uint64_t vector) {
    if (b->count > 0) {
        struct trace_line *last = &b->lines[b->count - 1];
        if (kind == TRACE_RETURN && last->kind == kind && last->address == address) {
            last->repeats++;
            return true;
        }
    }
    if (b->count == BACKTRACE_MAX) {
        b->more = true;
        return false;
    }
    b->lines[b->count++] = (struct trace_line){ address, 0, (uint16_t)vector, (uint8_t)kind };
    return true;
}

/* The place where the code itself was. If that is no code, it jumped or
   called through a bad pointer: a call has just pushed where it came from. */
static bool add_place(struct backtrace *b, uint64_t rip, uint64_t rsp, enum trace_kind kind, uint64_t vector) {
    if (!add(b, rip, kind, vector)) return false;
    uint64_t caller;
    if (ksyms_is_code(rip) || !read_word(rsp, &caller) || !ksyms_is_code(caller)) return true;
    return add(b, caller, TRACE_RETURN, 0);
}

/* If a call returns to an entry stub: the registers it saved at `saved`. */
static bool entry_registers(uint64_t returns_to, uint64_t saved, struct interrupt_frame *out) {
    int vector = returns_to == (uint64_t)nmi_return ? 2
               : returns_to == (uint64_t)debug_return ? 1
               : returns_to == (uint64_t)machine_check_return ? 18 : -1;
    if (vector < 0 && returns_to != (uint64_t)common_return && returns_to != (uint64_t)syscall_return) return false;
    size_t size = vector < 0 ? sizeof(struct interrupt_frame) : sizeof(struct nmi_frame);
    if (!vmm_readable(saved) || !vmm_readable(saved + size - 8)) return false;     /* two pages at most */
    if (vector < 0) *out = *(const struct interrupt_frame *)saved;
    else nmi_frame_convert((const struct nmi_frame *)saved, vector, out);
    return true;
}

/* Add the callers, from the frame at rbp on. */
static void walk(struct backtrace *b, uint64_t rbp) {
    for (int depth = 0; depth < MAX_DEPTH; depth++) {
        uint64_t caller_rbp, returns_to;
        if (!read_word(rbp, &caller_rbp) || !read_word(rbp + 8, &returns_to)) return;
        if (!ksyms_is_code(returns_to)) return;                /* where the thread began */
        struct interrupt_frame f;
        if (entry_registers(returns_to, rbp + 16, &f)) {
            if ((f.cs & 3) == 3) {
                add(b, f.rip, f.vector == 0x80 ? TRACE_SYSCALL : TRACE_USER,
                    f.vector == 0x80 ? f.rax : f.vector);
                return;
            }
            if (!add_place(b, f.rip, f.rsp, TRACE_INTERRUPTED, f.vector)) return;
            rbp = f.rbp;                /* maybe on another stack: any address may follow */
            continue;
        }
        if (!add(b, returns_to, TRACE_RETURN, 0)) return;
        if (caller_rbp <= rbp) return;  /* a stack grows down: callers are above */
        rbp = caller_rbp;
    }
}

void backtrace_from(struct backtrace *b, uint64_t rip, uint64_t rsp, uint64_t rbp) {
    b->count = 0;
    b->more = false;
    add_place(b, rip, rsp, TRACE_HERE, 0);
    walk(b, rbp);
}

void backtrace_from_call(struct backtrace *b, uint64_t returns_to, uint64_t rbp) {
    b->count = 0;
    b->more = false;
    add(b, returns_to, TRACE_RETURN, 0);
    walk(b, rbp);
}

__attribute__((noinline)) void backtrace_here(struct backtrace *b) {
    const uint64_t *frame = __builtin_frame_address(0);
    backtrace_from_call(b, frame[1], frame[0]);
}

static void print_lines(const struct backtrace *b, trace_printer print, bool names) {
    int count = b->count < BACKTRACE_MAX ? b->count : BACKTRACE_MAX;
    for (int i = 0; i < count; i++) {
        const struct trace_line *l = &b->lines[i];
        if (l->kind == TRACE_SYSCALL) {
            print("  -- system call %u, from the program at %p\n", l->vector, (void *)l->address);
            continue;
        }
        if (l->kind == TRACE_USER) {
            print("  -- interrupt %u, in the program at %p\n", l->vector, (void *)l->address);
            continue;
        }
        if (l->kind == TRACE_INTERRUPTED) {
            print("  -- %s %u, in:\n", l->vector < 32 ? "exception" : "interrupt", l->vector);
        }
        /* A call that never returns can be the last thing in its function, and
           then the return address is in the next one: look at the call. */
        uint64_t offset, back = l->kind == TRACE_RETURN ? 1 : 0;
        const char *name = names ? ksyms_lookup(l->address - back, NULL, &offset) : NULL;
        const char *module = names && !name ? ksyms_module(l->address - back, &offset) : NULL;
        if (name) print("  %p  %s+0x%lx", (void *)l->address, name, offset + back);
        else if (module) print("  %p  module %s, 0x%lx into its code", (void *)l->address, module, offset + back);
        else print("  %p", (void *)l->address);
        if (l->repeats) print("  (and %u more times)", l->repeats);
        print("\n");
    }
    if (b->more) print("  ... and more\n");
}

void backtrace_print(const struct backtrace *b, trace_printer print) {
    print_lines(b, print, true);
}

void backtrace_print_plain(const struct backtrace *b, trace_printer print) {
    print_lines(b, print, false);
}
