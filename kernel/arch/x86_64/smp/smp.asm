; ap_entry(struct limine_mp_info *info)
; Where Limine sends each application processor (AP) once we release it.
; It arrives in 64-bit mode on a small Limine stack, using Limine's page
; tables. Move it onto our page tables and its own stack, then call C.

bits 64
section .text
global ap_entry
extern ap_main
extern kernel_cr3

ap_entry:
    mov rsi, [rdi + 24]     ; info->extra_argument: our struct cpu for this CPU
    mov rax, [rel kernel_cr3]
    mov cr3, rax            ; our page tables, as on the BSP
    mov rsp, [rsi + 8]      ; cpu->stack_top: its own kernel stack
    xor ebp, ebp            ; no caller frame (helps debuggers)
    mov rdi, rsi            ; ap_main(cpu)
    call ap_main
.hang:                      ; ap_main never returns
    cli
    hlt
    jmp .hang
