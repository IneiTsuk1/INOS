; switch_context(uint64_t *old_rsp, uint64_t new_rsp)
; Save the running thread's registers on its own stack, store its stack
; pointer in *old_rsp, then load new_rsp and restore that thread's registers.
; The final ret continues the new thread where it last called switch_context.

bits 64
section .text
global switch_context

switch_context:
    ; The C calling convention says a function must keep these six registers
    ; unchanged for its caller. Everything else the caller already saved.
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15

    mov [rdi], rsp          ; old thread: remember where its stack is
    mov rsp, rsi            ; new thread: switch to its stack

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret                     ; return into the new thread
