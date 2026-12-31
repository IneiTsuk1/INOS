#pragma once
#include <stdint.h>

/* The arithmetic of sound.c: from one rate to another, louder and softer, and
   several sounds into one. It knows no card and no lock, so the unit tests can
   run it (tests/unit/test_mix.c).

   A frame is a sample for the left ear and one for the right, 16 bits each.
   Frames are kept in rings, whose size is a power of two. A place in a ring is
   counted from its first use on and never wraps: `at & (size - 1)`. */

struct frame {
    int16_t left, right;
};

struct frame_ring {
    struct frame *frames;
    uint32_t size;                  /* in frames: a power of two */
};

/* Where a sound that is played at another rate is between two frames of it:
   `phase` / `to` of the way from the frame at `at` to the next. */
struct resampler {
    uint32_t from, to;              /* frames a second */
    uint32_t phase;                 /* less than `to` */
    uint64_t at;                    /* the frame that is next */
};

/* A volume of 0 to 100 as mix_add takes it. An ear hears half of the volume as
   half as loud when it is squared. */
#define MIX_LOUDEST 65536
uint32_t mix_gain(uint32_t volume);

/* Take frames of `in` from r->at up to `end`, and make at most `most` at the
   other rate of them, which are added to what is in `out` from `out_at` on; what
   gets too loud stays at the loudest. How many it made. Between the last frame
   and what may follow it, it makes do with the last. */
uint32_t mix_add(struct resampler *r, const struct frame_ring *in, uint64_t end,
                 const struct frame_ring *out, uint64_t out_at, uint32_t most, uint32_t gain);

/* The same, but it replaces what is in `out`, and does not guess: a frame between
   the last one and the next waits until that has come. */
uint32_t mix_copy(struct resampler *r, const struct frame_ring *in, uint64_t end,
                  const struct frame_ring *out, uint64_t out_at, uint32_t most);

/* Silence. */
void mix_clear(const struct frame_ring *ring, uint64_t at, uint64_t count);

/* Samples as programs give and take them: 1 or 2 channels. */
void mix_from_samples(const struct frame_ring *out, uint64_t at, const void *samples, uint32_t channels, uint32_t count);
void mix_to_samples(void *samples, uint32_t channels, const struct frame_ring *in, uint64_t at, uint32_t count);
