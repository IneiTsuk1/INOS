; enter_user_mode(uint64_t rip, uint64_t rsp)
; Jump to `rip` in ring 3 (user mode), with the stack pointer set to `rsp`.
; There is no direct "go to user mode" instruction: we build the five values
; an interrupt would have pushed, and "return" from that pretend interrupt.

bits 64
section .text
global enter_user_mode

USER_DATA equ 0x18 | 3      ; selector | requested privilege level 3
USER_CODE equ 0x20 | 3

enter_user_mode:
    ; No interrupt may come between the swapgs and the iretq: it would find
    ; itself in the kernel with the program's GS, and the first look at this
    ; CPU's struct cpu would fault, again and again until the CPU resets.
    ; The iretq turns interrupts back on, with the RFLAGS below.
    cli
    mov ax, USER_DATA
    mov ds, ax
    mov es, ax

    push USER_DATA          ; SS
    push rsi                ; RSP: the user stack
    push 0x202              ; RFLAGS: bit 9 (IF) set, so interrupts stay on
    push USER_CODE          ; CS
    push rdi                ; RIP: where the user code starts
    swapgs                  ; GS: the program's value; the kernel's waits in KERNEL_GS_BASE
    iretq                   ; pops all five and drops to ring 3

; enter_user_frame(const struct interrupt_frame *frame)
; Return to user mode with every register from `frame`, as the end of an
; interrupt would: fork's child starts like this, from a copy of its
; parent's system call frame (with rax = 0). Call it with interrupts off.
global enter_user_frame
enter_user_frame:
    mov ax, USER_DATA
    mov ds, ax
    mov es, ax
    mov rsp, rdi            ; the frame: r15 first, as interrupts.asm pushes it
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
    add rsp, 16             ; the vector and error code
    swapgs                  ; GS: the program's value
    iretq                   ; RIP, CS, RFLAGS, RSP, SS
