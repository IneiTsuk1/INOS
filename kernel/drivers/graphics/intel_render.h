#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "devguard.h"
#include "drawing.h"

/* Drawing with the 3D engine of Intel's Bay Trail (intel_gpu.c, which has the rings, the display and the
   blitter). Everything here is called by intel_gpu.c with its lock held, one caller at a time. */

/* ---- The card's addresses ---- */

#define INTEL_MB(n)       ((uint32_t)(n) << 20)
#define INTEL_BASE        INTEL_MB(64)      /* ours begin there, */
#define INTEL_ROOM        INTEL_MB(65)      /* and a picture as large as the screen gets so many */
#define INTEL_RENDER_AT   INTEL_MB(263)     /* from here on they are intel_render.c's: */
#define INTEL_STATUS      INTEL_RENDER_AT                   /* (the page for the numbers of its ring) */
#define INTEL_STATE       (INTEL_RENDER_AT + 0x10000)       /* tables that the commands point to */
#define INTEL_SHADERS     (INTEL_RENDER_AT + 0x20000)
#define INTEL_CANVAS      (INTEL_RENDER_AT + INTEL_MB(1))   /* what is drawn, as large as the screen */
#define INTEL_KEPT        (INTEL_CANVAS + INTEL_ROOM)       /* DRAW_KEEP's */
#define INTEL_CELLS       (INTEL_KEPT + INTEL_ROOM)         /* two small ones for the glass */
#define INTEL_CELLS_ROOM  INTEL_MB(8)
#define INTEL_PICTURES    (INTEL_CELLS + 2 * INTEL_CELLS_ROOM)
#define INTEL_RENDER_END  (INTEL_PICTURES + INTEL_MB(512))  /* below 1 GiB: a small GTT ends there */

/* ---- intel_gpu.c has these for intel_render.c ---- */

/* The card reaches these pages at `address`; phys 0: no more. It learns that with the next list. */
void intel_map(uint32_t address, uint64_t phys, uint64_t pages, bool writes);
/* From the CPU's caches to memory; and what the CPU reads next comes from there. */
void intel_write_back(const volatile void *at, uint64_t bytes);
uint32_t intel_read(uint32_t reg);
void intel_write(uint32_t reg, uint32_t value);
/* Registers where each bit is written only if the bit 16 above it is set. */
#define INTEL_SET(bits)   ((bits) << 16 | (bits))
#define INTEL_CLEAR(bits) ((bits) << 16)

/* A list of commands for the 3D engine: begin, at most INTEL_MOST_WORDS words, finish. That returns when they
   are done, and all that they drew is in memory. False: it hangs, or the card was switched off. */
#define INTEL_MOST_WORDS 13000
void intel_begin(void);
void intel_word(uint32_t value);
bool intel_finish(void);

/* The blitter copies pixels, and is done when this returns. All in bytes but width and height. */
bool intel_copy(uint32_t to, uint32_t to_pitch, uint32_t from, uint32_t from_pitch, int width, int height);

/* PIPE_CONTROL: waits, writes caches back and empties them. */
#define PIPE_CONTROL        0x7A000003u     /* 5 words: this, what, an address and a number of 64 bits to write there */
#define PIPE_FLUSH_DEPTH    (1u << 0)
#define PIPE_WAIT_PIXELS    (1u << 1)
#define PIPE_FORGET_STATE   (1u << 2)
#define PIPE_FORGET_CONSTANTS (1u << 3)
#define PIPE_FORGET_VERTICES (1u << 4)
#define PIPE_FLUSH_DATA     (1u << 5)
#define PIPE_FLUSH          (1u << 7)
#define PIPE_FORGET_TEXTURES (1u << 10)
#define PIPE_FORGET_PROGRAMS (1u << 11)
#define PIPE_FLUSH_TARGET   (1u << 12)
#define PIPE_WAIT_DEPTH     (1u << 13)
#define PIPE_WRITE_NUMBER   (1u << 14)
#define PIPE_CLEAR_MEDIA    (1u << 16)
#define PIPE_FORGET_TLB     (1u << 18)
#define PIPE_WAIT           (1u << 20)      /* for all that came before */
#define PIPE_USE_GTT        (1u << 24)
#define INTEL_SCRATCH       0x140           /* in the page of numbers: for one that nobody reads */

/* ---- intel_render.c ---- */

/* Once: its shaders. False: no memory. */
bool intel_render_setup(struct device_guard *guard);
/* The engine is on, and knows nothing. `pixels`: where the card finds what DRAW_UPLOAD takes. False: no memory. */
bool intel_render_start(int width, int height, uint32_t pitch, uint32_t pixels);
/* Draws one of each kind, and looks. `pixels` is that memory. */
bool intel_render_trial(uint32_t *pixels);
/* As `draw` in gpu.h, but for DRAW_SHOW: into INTEL_CANVAS. */
bool intel_render(const struct display_draw *commands, int count);
/* The device's memory was taken back. */
void intel_render_gone(void);
