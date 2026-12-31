/* Going on by a line or an instruction, over calls or into them, and to the end
   of a function. All of it is made of single steps, and breakpoints for the time
   that a call takes. */
#include "debug.h"
#include <stdio.h>
#include <string.h>

/* Is the instruction at `address` a call? E8, or FF /2, behind any prefixes. */
static bool is_call(uint64_t address) {
    uint8_t code[8];
    if (!memory_read(address, code, sizeof(code))) return false;
    int i = 0;
    while (i < 5 && ((code[i] >= 0x40 && code[i] <= 0x4F) || code[i] == 0x66 || code[i] == 0x67 || code[i] == 0x2E ||
                     code[i] == 0x3E || code[i] == 0xF2)) {
        i++;
    }
    return code[i] == 0xE8 || (code[i] == 0xFF && ((code[i + 1] >> 3) & 7) == 2);
}

/* To where the function that just began returns. */
static bool leave_call(void) {
    struct ptrace_regs r;
    uint64_t back;
    if (!regs_read(thread, &r) || !memory_read(r.rsp, &back, sizeof(back))) return false;
    return target_go_to(back, r.rsp);
}

/* One instruction, or a whole call. *entered: it went into a function that has
   lines, and stopped after that made its frame. False if it is time to stop. */
static bool advance(bool into, bool *entered) {
    struct ptrace_regs r;
    *entered = false;
    if (!regs_read(thread, &r)) return false;
    bool call = is_call(r.rip);
    uint64_t sp = r.rsp;
    if (!target_step(-1) || !stepped()) return false;
    if (!call || !regs_read(thread, &r) || r.rsp != sp - 8) return true;
    struct module *m;
    if (!into || line_at(r.rip, &m) == NULL) return leave_call();
    uint64_t body = function_body(r.rip);
    *entered = true;
    return body == r.rip || target_go_to(body, 0);
}

/* A new line begins here: of another number, or after a return or a call. */
void step_line(bool into) {
    struct module *m, *now_in;
    struct ptrace_regs r;
    if (!regs_read(thread, &r)) return;
    const struct line *l = line_at(r.rip, &m);
    uint32_t number = l ? l->number : 0, file = l ? l->file : 0;
    const struct symbol *function = symbol_at(r.rip, NULL);
    if (l == NULL) {
        printf("There are no lines for this code: finish leaves it, stepi makes one step\n");
        return;
    }
    for (;;) {
        bool entered;
        if (!advance(into, &entered)) break;
        if (interrupted || entered) break;
        if (!regs_read(thread, &r)) return;
        const struct line *now = line_at(r.rip, &now_in);
        if (now == NULL) {
            /* It returned to code without lines, or jumped there: out of it, if it
               was called. */
            struct module *in;
            const struct symbol *s = symbol_at(r.rip, &in);
            if (s == NULL || r.rip != in->base + s->address) break;
            if (!leave_call()) break;
            continue;
        }
        bool elsewhere = now->number != number || now->file != file || symbol_at(r.rip, NULL) != function;
        if (elsewhere && now->begins && now_in->base + now->address == r.rip) break;
        /* A return into the middle of a line: that line goes on to its end. */
        if (symbol_at(r.rip, NULL) != function) {
            function = symbol_at(r.rip, NULL);
            number = now->number;
            file = now->file;
        }
    }
    interrupted = false;
    report_stop();
}

void step_instruction(bool into) {
    struct ptrace_regs r;
    if (!regs_read(thread, &r)) return;
    bool call = !into && is_call(r.rip);
    uint64_t sp = r.rsp;
    if (!target_step(-1)) return;
    if (call && stepped() && regs_read(thread, &r) && r.rsp == sp - 8) leave_call();
    report_stop();
}

void finish(void) {
    uint64_t callers[2];
    struct ptrace_regs r;
    if (stack_trace(callers, 2) < 2 || !regs_read(thread, &r)) {
        printf("Nobody called this function\n");
        return;
    }
    if (target_go_to(callers[1], r.rsp) && regs_read(thread, &r)) {
        printf("It gives %ld (0x%lx)\n", (long)r.rax, r.rax);
    }
    report_stop();
}
