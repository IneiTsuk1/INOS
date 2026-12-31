#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The 3D engine of the simulated Bay Trail (test_intel_gpu.c): it carries out the commands that
   intel_render.c gives, runs the shaders, and counts what a real one would answer with a hang or
   a wrong picture. */

/* test_intel_gpu.c: a word at an address of the card's, as its page table has it. NULL counts as wrong. */
uint32_t *card_memory(uint32_t address, bool write);

/* One command, at `head` of the ring at `start`. How many words it has; 0: it hangs. */
uint32_t engine_command(uint32_t start, uint32_t head, uint32_t size);
void engine_reset(void);
extern int engine_wrong;            /* what went wrong; each is printed */
extern int engine_drawings, engine_sends;
extern bool engine_sloppy;          /* it draws one colour a little wrong */
