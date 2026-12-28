#include "mix.h"
#include "string.h"

uint32_t mix_gain(uint32_t volume) {
    return volume >= 100 ? MIX_LOUDEST : volume * volume * MIX_LOUDEST / 10000;
}

static struct frame *place(const struct frame_ring *ring, uint64_t at) {
    return &ring->frames[at & (ring->size - 1)];
}

/* `phase` / `to` of the way from a to b. */
static int32_t between(int32_t a, int32_t b, uint32_t phase, uint32_t to) {
    return a + (int32_t)((int64_t)(b - a) * phase / to);
}

static int16_t fit(int64_t sample) {
    return (int16_t)(sample > INT16_MAX ? INT16_MAX : sample < INT16_MIN ? INT16_MIN : sample);
}

/* The next frame at the other rate. The last one that there is stands for the
   one after it, which has not come yet. */
static struct frame next(struct resampler *r, const struct frame_ring *in, uint64_t end) {
    struct frame f = *place(in, r->at);
    if (r->phase > 0 && r->at + 1 < end) {
        const struct frame *after = place(in, r->at + 1);
        f.left = (int16_t)between(f.left, after->left, r->phase, r->to);
        f.right = (int16_t)between(f.right, after->right, r->phase, r->to);
    }
    uint64_t phase = (uint64_t)r->phase + r->from;
    r->at += phase / r->to;
    r->phase = (uint32_t)(phase % r->to);
    return f;
}

/* From a higher rate to a lower one, the last step may go past the end: then the
   next call begins there. */
uint32_t mix_add(struct resampler *r, const struct frame_ring *in, uint64_t end,
                 const struct frame_ring *out, uint64_t out_at, uint32_t most, uint32_t gain) {
    uint32_t made = 0;
    for (; made < most && r->at < end; made++) {
        struct frame f = next(r, in, end), *to = place(out, out_at + made);
        to->left = fit(to->left + (int64_t)f.left * gain / MIX_LOUDEST);
        to->right = fit(to->right + (int64_t)f.right * gain / MIX_LOUDEST);
    }
    return made;
}

uint32_t mix_copy(struct resampler *r, const struct frame_ring *in, uint64_t end,
                  const struct frame_ring *out, uint64_t out_at, uint32_t most) {
    uint32_t made = 0;
    for (; made < most && r->at < end && (r->phase == 0 || r->at + 1 < end); made++) {
        *place(out, out_at + made) = next(r, in, end);
    }
    return made;
}

void mix_clear(const struct frame_ring *ring, uint64_t at, uint64_t count) {
    if (count > ring->size) count = ring->size;
    for (uint64_t i = 0; i < count; i++) *place(ring, at + i) = (struct frame){ 0, 0 };
}

void mix_from_samples(const struct frame_ring *out, uint64_t at, const void *samples, uint32_t channels, uint32_t count) {
    const uint8_t *from = samples;              /* a program's bytes: at any address */
    for (uint32_t i = 0; i < count; i++, from += channels * sizeof(int16_t)) {
        struct frame *f = place(out, at + i);
        memcpy(&f->left, from, sizeof(int16_t));
        memcpy(&f->right, from + (channels == 2 ? sizeof(int16_t) : 0), sizeof(int16_t));
    }
}

void mix_to_samples(void *samples, uint32_t channels, const struct frame_ring *in, uint64_t at, uint32_t count) {
    uint8_t *to = samples;
    for (uint32_t i = 0; i < count; i++, to += channels * sizeof(int16_t)) {
        struct frame f = *place(in, at + i);
        if (channels == 1) f.left = (int16_t)((f.left + f.right) / 2);
        memcpy(to, &f, channels * sizeof(int16_t));
    }
}
