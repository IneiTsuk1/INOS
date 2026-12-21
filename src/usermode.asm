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
