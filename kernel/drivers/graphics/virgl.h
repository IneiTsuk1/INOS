#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "drawing.h"
#include "gpu.h"

/* Drawing with the 3D kind of virtio-gpu, in "virgl", the language that QEMU's host
   library (virglrenderer) takes. virtio_gpu.c gives it the queue, and the first five
   resource numbers are that file's. */

#define VIRGL_CONTEXT 1

/* ---- virtio_gpu.c has these for virgl.c, all with its lock held ---- */

/* What a texture is for. */
#define VIRGL_TARGET  (1u << 1)
#define VIRGL_SAMPLED (1u << 3)
#define VIRGL_VERTEX  (1u << 4)
#define VIRGL_SCANOUT (1u << 18)

/* Room for the next `count` words of commands, at most VIRGL_MOST. They go to the card in the order in
   which they, and the calls below, were made. Never NULL: if the card is gone, nobody reads them. */
#define VIRGL_MOST 2048
uint32_t *vgpu_words(int count);
/* A resource for the context. bytes 0: no memory of ours is behind it. target: 2 a picture, 0 a buffer. */
void vgpu_make(uint32_t resource, uint32_t target, uint32_t format, uint32_t bind, int width, int height,
               uint64_t phys, uint64_t bytes);
void vgpu_unmake(uint32_t resource);
/* From (to) the memory behind it, `offset` bytes from its start and `stride` bytes from row to row. */
void vgpu_transfer(uint32_t resource, const struct display_rect *part, uint64_t offset, uint32_t stride, bool to_card);
/* The screen's resource shows this part. */
void vgpu_flush(const struct display_rect *part);
/* All of it is done. False: something failed. */
bool vgpu_finish(void);

/* ---- virgl.c ---- */

/* The card shows a new picture of this size: `screen` is its resource, `memory` what DRAW_UPLOAD takes
   pixels from. No commands yet. */
void virgl_reset(uint32_t screen, int width, int height, uint64_t memory);
/* As `draw` in gpu.h. *able: false if the host draws something wrong, or not at all. */
bool virgl_draw(const struct display_draw *commands, int count, uint32_t *trial, uint64_t trial_phys, bool *able);
#define VIRGL_TRIAL DRAWING_TRIAL_SIZE  /* `trial` is a square of so many pixels, which the card may write */
