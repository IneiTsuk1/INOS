/* Every program starts here. The kernel jumps to _start (the ELF entry
   point) with the stack as the System V ABI lays it out: argc at the
   stack pointer, then argv[0..argc-1], NULL, the environment, NULL.
   _start hands them to __libc_start (lib/inos.c), which runs main and
   ends the program with its result. */
__asm__(".text\n"
        ".global _start\n"
        "_start:\n"
        "    xor %ebp, %ebp\n"              /* the outermost frame */
        "    mov (%rsp), %rdi\n"            /* argc */
        "    lea 8(%rsp), %rsi\n"           /* argv */
        "    lea 8(%rsi,%rdi,8), %rdx\n"    /* envp: after argv's NULL */
        "    and $-16, %rsp\n"              /* aligned for the call */
        "    call __libc_start\n"
        "    ud2\n");
