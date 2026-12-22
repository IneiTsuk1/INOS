/* Non-local jumps (setjmp.c): the callee-saved registers, the stack
   pointer, the return address, and for sigsetjmp the signal mask. */
#pragma once
#include <stdint.h>

typedef struct {
    uint64_t registers[8];          /* rbx rbp r12 r13 r14 r15 rsp rip */
    uint64_t mask_saved, mask;      /* sigsetjmp */
} jmp_buf[1];
typedef jmp_buf sigjmp_buf;

int setjmp(jmp_buf env) __attribute__((returns_twice));
__attribute__((noreturn)) void longjmp(jmp_buf env, int value);
int _setjmp(jmp_buf env) __attribute__((returns_twice));
__attribute__((noreturn)) void _longjmp(jmp_buf env, int value);
int sigsetjmp(sigjmp_buf env, int save_mask) __attribute__((returns_twice));
__attribute__((noreturn)) void siglongjmp(sigjmp_buf env, int value);
