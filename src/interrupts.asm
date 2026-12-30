; Entry points for interrupt vectors 0-47: the 32 CPU exceptions,
; then the 16 hardware interrupts from the PIC.
; Every stub makes the stack look the same, then jumps to one shared routine.

bits 64
section .text

extern interrupt_dispatch          ; the C function in idt.c

; For exceptions where the CPU does NOT push an error code,
; push a 0 so every stack frame has the same shape.
%macro STUB_NO_ERROR 1
stub_%1:
    push 0                         ; fake error code
    push %1                        ; vector number
    jmp common_stub
%endmacro

; For exceptions where the CPU DOES push an error code.
%macro STUB_ERROR 1
stub_%1:
    push %1                        ; vector number (error code is already there)
    jmp common_stub
%endmacro

extern return_without_iretq_frame, nmi_safe_return   ; nmi.asm and nmi.c (step 45)

common_stub:
    ; Coming from user mode? Then GS holds the program's value: swap in the
    ; kernel's, which points at this CPU's struct cpu. The CS the CPU pushed
    ; is 3 slots up (above the vector, the error code and RIP); its low
    ; two bits are the privilege level we came from.
    test qword [rsp + 24], 3
    jz .from_kernel
    swapgs
.from_kernel:
global common_stub.on_thread_stack ; debug_entry in nmi.asm comes in here
.on_thread_stack:
    ; Save every general-purpose register: the interrupted code expects
    ; to find them unchanged when it continues.
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp                   ; argument 1: pointer to everything we saved
    cld                            ; C code expects the direction flag clear
    call interrupt_dispatch
global common_stub.return          ; the stack traces look for it (backtrace.c)
.return:

    ; Going back into an NMI handler (step 45)? Then iretq would let the
    ; next NMI in too early: nmi.asm returns another way. CS is above the
    ; 15 registers, the vector, the error code and RIP.
    test qword [rsp + 144], 3
    jnz .no_nmi
    cmp dword [gs:24], 0           ; this CPU's in_nmi (cpu.h)
    je .no_nmi
    cmp byte [rel nmi_safe_return], 0
    jne return_without_iretq_frame
.no_nmi:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                    ; remove the vector number and error code
    ; Going back to user mode? Give the program its GS back. (CS is now one
    ; slot up, above RIP.)
    test qword [rsp + 8], 3
    jz .to_kernel
    swapgs
.to_kernel:
    iretq                          ; return to the interrupted code

; Vectors 8, 10-14, 17, 21, 29 and 30 come with an error code.
STUB_NO_ERROR 0
STUB_NO_ERROR 1
STUB_NO_ERROR 2
STUB_NO_ERROR 3
STUB_NO_ERROR 4
STUB_NO_ERROR 5
STUB_NO_ERROR 6
STUB_NO_ERROR 7
STUB_ERROR    8
STUB_NO_ERROR 9
STUB_ERROR    10
STUB_ERROR    11
STUB_ERROR    12
STUB_ERROR    13
STUB_ERROR    14
STUB_NO_ERROR 15
STUB_NO_ERROR 16
STUB_ERROR    17
STUB_NO_ERROR 18
STUB_NO_ERROR 19
STUB_NO_ERROR 20
STUB_ERROR    21
STUB_NO_ERROR 22
STUB_NO_ERROR 23
STUB_NO_ERROR 24
STUB_NO_ERROR 25
STUB_NO_ERROR 26
STUB_NO_ERROR 27
STUB_NO_ERROR 28
STUB_ERROR    29
STUB_ERROR    30
STUB_NO_ERROR 31

; Vectors 32-47: hardware interrupts (IRQ 0-15) from the PIC. No error codes.
%assign i 32
%rep 16
STUB_NO_ERROR i
%assign i i+1
%endrep

; Vectors 56 to 87: MSI and MSI-X interrupts of any driver (msi.h).
%assign i 56
%rep 32
STUB_NO_ERROR i
%assign i i+1
%endrep

; Vectors 48 to 55 and 255 come from the local APIC (lapic.h): its timer,
; IPIs from other CPUs (49 "wake up", 50 "run a function"), a device's MSI
; (51, step 42), the MSI-X queues (52-55, step 42), and spurious interrupts.
global stub_48, stub_49, stub_50, stub_51, stub_52, stub_53, stub_54, stub_55, stub_255
STUB_NO_ERROR 48
STUB_NO_ERROR 49
STUB_NO_ERROR 50
STUB_NO_ERROR 51
STUB_NO_ERROR 52
STUB_NO_ERROR 53
STUB_NO_ERROR 54
STUB_NO_ERROR 55
STUB_NO_ERROR 255

; Vector 128 (0x80): system calls from user programs.
global stub_128
STUB_NO_ERROR 128

; A table of the 48 stub addresses, so C can loop over them. The kernel
; is position independent (KASLR, item 75): these addresses are fixed up
; when it is loaded, so the table lives with the data, not in .rodata.
section .data.rel.ro progbits alloc noexec write align=8
global interrupt_stubs
interrupt_stubs:
%assign i 0
%rep 48
    dq stub_%+i
%assign i i+1
%endrep

; The 32 stubs for vectors 56 to 87, for idt_init.
global msi_stubs
msi_stubs:
%assign i 56
%rep 32
    dq stub_%+i
%assign i i+1
%endrep
