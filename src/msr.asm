; Model-specific registers that may not be there. Reading or writing one that
; the CPU does not have is a general protection fault. In these two functions,
; and only there, that is an answer: idt.c goes on at msr_try_fault
; (msr_fault in msr.h).
bits 64
section .text

global msr_read_try
global msr_read_access
global msr_write_try
global msr_write_access
global msr_try_fault

; bool msr_read_try(uint32_t msr, uint64_t *value)
msr_read_try:
    mov ecx, edi
msr_read_access:
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rsi], rax
    mov eax, 1
    ret

; bool msr_write_try(uint32_t msr, uint64_t value)
msr_write_try:
    mov ecx, edi
    mov eax, esi
    mov rdx, rsi
    shr rdx, 32
msr_write_access:
    wrmsr
    mov eax, 1
    ret

msr_try_fault:
    xor eax, eax
    ret
