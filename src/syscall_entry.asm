; syscall_entry: where the syscall instruction lands.
;
; int 0x80 is a full interrupt: the CPU looks up the IDT gate, checks
; privileges, switches to the TSS stack and pushes five values, and iretq
; undoes all of that. The syscall instruction skips the lot. It only puts the
; user's RIP in RCX and RFLAGS in R11, loads the kernel's CS and SS from the
; STAR MSR and jumps to the address in LSTAR, with the flags in SFMASK cleared
; (interrupts, the trap flag, direction and AC: see syscall_init_cpu).
; sysret goes back the same cheap way.
;
; It does NOT switch stacks, so the first thing we do is find this thread's
; kernel stack (through GS) and build the same frame int 0x80 would have
; built. Then syscall_dispatch cannot tell the two apart.

bits 64
section .text
global syscall_entry
extern syscall_dispatch

USER_DATA        equ 0x18 | 3
USER_CODE        equ 0x20 | 3
KERNEL_DATA      equ 0x10
CPU_SYSCALL_STACK equ 32         ; offsetof(struct cpu, syscall_stack), checked in cpu.c
CPU_USER_RSP     equ 40          ; offsetof(struct cpu, syscall_user_rsp)
CPU_IRETQ        equ 48          ; offsetof(struct cpu, syscall_iretq)

syscall_entry:
    swapgs                         ; GS: this CPU's struct cpu
    mov [gs:CPU_USER_RSP], rsp     ; park the program's stack pointer ...
    mov rsp, [gs:CPU_SYSCALL_STACK]; ... and move onto the thread's kernel stack

    ; What the CPU pushes for an interrupt from user mode:
    push USER_DATA                 ; SS
    push qword [gs:CPU_USER_RSP]   ; RSP
    push r11                       ; RFLAGS, saved by syscall
    push USER_CODE                 ; CS
    push rcx                       ; RIP, saved by syscall
    ; And what our interrupt stubs push:
    push 0                         ; error code
    push 0x80                      ; vector: "a system call"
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

    mov rdi, rsp                   ; struct interrupt_frame *
    call syscall_dispatch          ; interrupts stay off, as with int 0x80's gate
global syscall_entry.return        ; the stack traces look for it (backtrace.c)
.return:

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
    add rsp, 16                    ; the vector and error code
    ; Now RSP points at RIP, CS, RFLAGS, RSP, SS.

    ; sigreturn put back a whole interrupted context, RCX and R11 too:
    ; sysret would lose them, so go back with iretq.
    cmp qword [gs:CPU_IRETQ], 0
    jne .full_context

    ; Otherwise RCX and R11 are ours to use: syscall overwrites them
    ; anyway, and programs know it.

    ; sysret takes the return address from RCX without checking it. A
    ; non-canonical address (bit 47 or above set) would fault in ring 0
    ; on Intel CPUs, with the program's stack: go back with iretq then.
    mov rcx, [rsp]
    mov r11, rcx
    shr r11, 47
    jnz .with_iretq

    ; Some AMD CPUs keep a null SS's attributes across sysret: load a real
    ; one first (an interrupt in ring 0 may have left SS null).
    mov r11d, KERNEL_DATA
    mov ss, r11w
    mov r11, [rsp + 16]            ; RFLAGS for sysret
    mov rsp, [rsp + 24]            ; the program's stack
    swapgs                         ; the program's GS back
    o64 sysret                     ; RIP = RCX, RFLAGS = R11, CS/SS from STAR

.full_context:
    mov qword [gs:CPU_IRETQ], 0
.with_iretq:
    swapgs
    iretq
