; Paranoid entry points (step 45): NMIs (vector 2), debug exceptions
; (vector 1) and machine checks (vector 18).
;
; All three can arrive anywhere: even in the first instructions of another
; interrupt stub, after the CPU entered the kernel but before its swapgs.
; So the test the other stubs use (did we come from user mode?) cannot
; tell which GS base is loaded. This "paranoid entry" looks at GS itself.
; Each one runs on its own IST stack, set up in gdt.c.

bits 64
section .text

global nmi_entry, debug_entry, machine_check_entry
extern nmi_handler, debug_handler, machine_check_handler, nmi_nested_panic
extern fsgsbase_on                 ; a bool in nmi.c

MSR_GS_BASE equ 0xC0000101
CPU_IN_NMI  equ 24                 ; offsetof(struct cpu, in_nmi), checked in cpu.c

; PARANOID name, handler, kind: kind 2 is the NMI, 1 the others.
%macro PARANOID 3
global %1.return                   ; the stack traces look for it (backtrace.c)
%1:
    ; We are on this CPU's IST stack. The CPU pushed SS, RSP, RFLAGS, CS
    ; and RIP; gdt.c left a pointer to this CPU's struct cpu in the slot
    ; above them, at the top of the stack.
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
    ; 15 registers (120 bytes), then RIP, CS, RFLAGS, RSP, SS (40 bytes):
    ; the struct cpu pointer is at rsp + 160.
    mov rbx, [rsp + 160]
%if %3 == 2
    ; An NMI inside an NMI? The CPU holds a second NMI back until the
    ; first one's iretq, so this only happens if something in the
    ; handler returned with iretq early. Then the CPU has just written
    ; this NMI's frame over the first one's, on the same IST stack: the
    ; first can never return. Stop, and say so.
    cmp dword [rbx + CPU_IN_NMI], 0
    jne .nested
    mov dword [rbx + CPU_IN_NMI], 1
%endif

    cmp byte [rel fsgsbase_on], 0
    jne .with_fsgsbase

    ; Without FSGSBASE, user programs cannot change their GS base, which
    ; is 0; the kernel's is a higher-half address, whose top bit is set.
    ; So read the GS base the CPU is using and look at that bit.
    mov ecx, MSR_GS_BASE
    rdmsr                          ; edx:eax = the GS base in use
    mov r13, rdx
    shl r13, 32
    or r13, rax                    ; r13 = the whole GS base, for the report
    xor r12d, r12d                 ; r12 = 0: we did not swapgs
    test edx, edx
    js .gs_ready                   ; top bit set: it is the kernel's already
    swapgs
    mov r12d, 1                    ; remember to swap back
    jmp .gs_ready

.with_fsgsbase:
    ; With FSGSBASE, a program can put any value in its GS base, even a
    ; kernel address, so the top bit proves nothing. Save the GS base,
    ; whatever it is, and load the kernel's (this CPU's struct cpu).
    rdgsbase r12                   ; r12 = what to restore
    mov r13, r12                   ; r13 = the same, for the report
    wrgsbase rbx

.gs_ready:
    mov rdi, rsp                   ; argument 1: the saved registers and frame
    mov rsi, r13                   ; argument 2: the GS base that was loaded
    cld
    call %2                        ; r12, r13 and rbx survive: C saves them
.return:

    cmp byte [rel fsgsbase_on], 0
    jne .restore_base
    test r12, r12
    jz .gs_back
    swapgs                         ; we swapped on the way in
    jmp .gs_back
.restore_base:
    wrgsbase r12                   ; put back exactly what was there
.gs_back:
%if %3 == 2
    mov dword [rbx + CPU_IN_NMI], 0
%else
    ; A debug exception or machine check inside an NMI handler must not
    ; return with iretq: see return_without_iretq.
    test qword [rsp + 128], 3      ; the CS we return to
    jnz .iret
    cmp dword [rbx + CPU_IN_NMI], 0
    jne return_without_iretq
.iret:
%endif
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
    iretq                          ; after an NMI, this also lets the next NMI in
%if %3 == 2
.nested:
    mov rdi, rsp
    cld
    call nmi_nested_panic          ; never returns
%endif
%endmacro

PARANOID nmi_entry, nmi_handler, 2
PARANOID debug_in_kernel, debug_handler, 1

; A debug exception from user mode needs no paranoia: GS holds the program's
; value. And it has to leave the IST stack, which belongs to the CPU: the thread
; may sleep here, when a debugger steps it (trace.c). So put the same frame on the
; thread's own kernel stack, as an interrupt without an IST stack would have, and
; go on as one.
CPU_SYSCALL_STACK equ 32           ; offsetof(struct cpu, syscall_stack), checked in cpu.c
extern common_stub.on_thread_stack
debug_entry:
    test qword [rsp + 8], 3        ; the CS we came from
    jz debug_in_kernel
    swapgs
    push rbx
    mov rbx, rsp                   ; rbx, then RIP, CS, RFLAGS, RSP, SS
    mov rsp, [gs:CPU_SYSCALL_STACK]
    push qword [rbx + 40]          ; SS
    push qword [rbx + 32]          ; RSP
    push qword [rbx + 24]          ; RFLAGS
    push qword [rbx + 16]          ; CS
    push qword [rbx + 8]           ; RIP
    push 0                         ; no error code
    push 1                         ; the vector
    mov rbx, [rbx]                 ; the program's own again
    jmp common_stub.on_thread_stack
PARANOID machine_check_entry, machine_check_handler, 1

; Return from an exception to code inside an NMI handler, WITHOUT iretq.
;
; iretq ends the CPU's "NMI in progress" state, whichever handler runs
; it. So a page fault or breakpoint inside an NMI handler that returned
; with iretq would let the next NMI in at once, onto the same IST stack,
; over the first NMI's frame. Linux copes by keeping copies of the frame
; and detecting the nesting; we avoid it: popfq and ret do the same job as
; iretq here (same privilege level, same stack), without unblocking NMIs.
;
; On entry RSP points at the 15 saved registers, then 2 more slots (the
; vector and error code in common_stub; in a paranoid stub, the frame
; starts right after the registers, so the caller passes the right base).
global return_without_iretq, return_without_iretq_frame
return_without_iretq:
    ; Paranoid stubs: the frame is at rsp + 120.
    lea rax, [rsp + 120]
    jmp return_without_iretq_frame.go
return_without_iretq_frame:
    ; common_stub: the frame is at rsp + 136 (after vector and error code).
    lea rax, [rsp + 136]
.go:
    mov rcx, [rax + 24]            ; the interrupted RSP
    mov rdx, [rax]                 ; RIP
    mov rsi, [rax + 16]            ; RFLAGS
    sub rcx, 16
    ; Build a tiny frame on the interrupted stack, just below where it
    ; was: RFLAGS for popfq, then RIP for ret. It may overlap the top of
    ; the frame the CPU pushed, but we have read all we need from it.
    mov [rcx + 8], rdx
    mov [rcx], rsi
    mov [rsp + 120], rcx           ; keep the new RSP just above the registers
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
    mov rsp, [rsp]                 ; onto the interrupted stack
    popfq
    ret                            ; to RIP, with NMIs still blocked
