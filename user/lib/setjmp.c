/* setjmp and longjmp (setjmp.h). The jmp_buf holds the callee-saved
   registers, the stack pointer as it was before the call, and where the
   call returns to; longjmp puts them back and "returns" there again.
   The x87 and SSE control words are callee-saved too in the ABI, but no
   code here changes them between the two, so they are left alone. */
#include "libc.h"

__asm__ (
    ".section .text.setjmp,\"ax\",@progbits\n"
    ".globl setjmp, _setjmp\n"
    ".type setjmp, @function\n"
    ".type _setjmp, @function\n"
    "setjmp:\n"
    "_setjmp:\n"
    "    movq $0, 64(%rdi)\n"               /* no signal mask kept */
    "__setjmp_core:\n"
    "    mov %rbx, 0(%rdi)\n"
    "    mov %rbp, 8(%rdi)\n"
    "    mov %r12, 16(%rdi)\n"
    "    mov %r13, 24(%rdi)\n"
    "    mov %r14, 32(%rdi)\n"
    "    mov %r15, 40(%rdi)\n"
    "    lea 8(%rsp), %rdx\n"               /* the stack pointer after our return */
    "    mov %rdx, 48(%rdi)\n"
    "    mov (%rsp), %rdx\n"                /* and where we return to */
    "    mov %rdx, 56(%rdi)\n"
    "    xor %eax, %eax\n"
    "    ret\n"
    ".size setjmp, . - setjmp\n"

    ".globl sigsetjmp\n"
    ".type sigsetjmp, @function\n"
    "sigsetjmp:\n"
    "    test %esi, %esi\n"
    "    jz setjmp\n"
    "    push %rdi\n"                       /* also aligns the stack for the call */
    "    call __sigsetjmp_save\n"
    "    pop %rdi\n"
    "    jmp __setjmp_core\n"
    ".size sigsetjmp, . - sigsetjmp\n"

    ".globl longjmp, _longjmp\n"
    ".type longjmp, @function\n"
    ".type _longjmp, @function\n"
    "longjmp:\n"
    "_longjmp:\n"
    "    mov %esi, %eax\n"
    "    test %eax, %eax\n"
    "    jnz 1f\n"
    "    inc %eax\n"                        /* longjmp(env, 0) returns 1 */
    "1:  mov 0(%rdi), %rbx\n"
    "    mov 8(%rdi), %rbp\n"
    "    mov 16(%rdi), %r12\n"
    "    mov 24(%rdi), %r13\n"
    "    mov 32(%rdi), %r14\n"
    "    mov 40(%rdi), %r15\n"
    "    mov 48(%rdi), %rsp\n"
    "    jmp *56(%rdi)\n"
    ".size longjmp, . - longjmp\n"
    ".text\n");

__attribute__((visibility("hidden"), used)) void __sigsetjmp_save(sigjmp_buf env) {
    sigprocmask(SIG_BLOCK, NULL, (sigset_t *)&env->mask);
    env->mask_saved = 1;
}

void siglongjmp(sigjmp_buf env, int value) {
    if (env->mask_saved) sigprocmask(SIG_SETMASK, (const sigset_t *)&env->mask, NULL);
    longjmp(env, value);
}
