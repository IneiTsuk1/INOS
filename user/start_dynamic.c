/* Where a program with shared libraries begins, once the dynamic linker (user/ld)
   has loaded and linked them and set the stack canary. The other programs begin in
   start.c. The stack is as the kernel made it (docs/syscalls.md, "Program start"). */
__asm__(".text\n"
        ".global _start\n"
        "_start:\n"
        "    xor %ebp, %ebp\n"              /* the outermost frame */
        "    mov (%rsp), %rdi\n"            /* argc */
        "    lea 8(%rsp), %rsi\n"           /* argv */
        "    lea 8(%rsi,%rdi,8), %rdx\n"    /* envp: after argv's NULL */
        "    and $-16, %rsp\n"
        "    call *__libc_start@GOTPCREL(%rip)\n"
        "    ud2\n");
