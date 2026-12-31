/* The arithmetic of sound (kernel/drivers/audio/mix.c). */
#include "unit.h"
#include "mix.h"
#include "string.h"

#define SIZE 64

static struct frame from[SIZE], to[SIZE];
static const struct frame_ring in = { from, SIZE }, out = { to, SIZE };

static void ramp(int step) {
    for (int i = 0; i < SIZE; i++) from[i] = (struct frame){ (int16_t)(i * step), (int16_t)(-i * step) };
    memset(to, 0, sizeof(to));
}

TEST(mix_volume) {
    CHECK_INT(mix_gain(0), 0);
    CHECK_INT(mix_gain(100), MIX_LOUDEST);
    CHECK_INT(mix_gain(500), MIX_LOUDEST);
    CHECK_INT(mix_gain(50), MIX_LOUDEST / 4);
    for (uint32_t v = 1; v <= 100; v++) CHECK(mix_gain(v) > mix_gain(v - 1));
}

TEST(mix_same_rate) {
    struct resampler r = { .from = 48000, .to = 48000 };
    ramp(100);
    CHECK_INT(mix_add(&r, &in, 40, &out, 60, 100, MIX_LOUDEST), 40);        /* it goes round the end */
    CHECK_INT(r.at, 40);
    CHECK_INT(to[60].left, 0);
    CHECK_INT(to[63].left, 300);
    CHECK_INT(to[0].left, 400);
    CHECK_INT(to[0].right, -400);
    CHECK_INT(to[35].left, 3900);
    CHECK_INT(to[36].left, 0);
    r.at = 0;
    CHECK_INT(mix_add(&r, &in, 40, &out, 60, 10, MIX_LOUDEST / 2), 10);     /* on top of it, half as loud */
    CHECK_INT(to[0].left, 600);
    CHECK_INT(to[6].left, 1000);
}

TEST(mix_too_loud) {
    struct resampler r = { .from = 1, .to = 1 };
    from[0] = (struct frame){ 30000, -30000 };
    to[0] = (struct frame){ 30000, -30000 };
    mix_add(&r, &in, 1, &out, 0, 1, MIX_LOUDEST);
    CHECK_INT(to[0].left, 32767);
    CHECK_INT(to[0].right, -32768);
}

TEST(mix_rates) {
    struct resampler up = { .from = 24000, .to = 48000 };
    ramp(100);
    CHECK_INT(mix_add(&up, &in, 10, &out, 0, 100, MIX_LOUDEST), 20);
    CHECK_INT(to[2].left, 100);
    CHECK_INT(to[3].left, 150);                 /* in between */
    CHECK_INT(to[3].right, -150);
    CHECK_INT(to[19].left, 900);                /* nothing comes after the last */
    struct resampler down = { .from = 48000, .to = 16000 };
    ramp(100);
    CHECK_INT(mix_add(&down, &in, 10, &out, 0, 100, MIX_LOUDEST), 4);
    CHECK_INT(to[3].left, 900);
    CHECK_INT(down.at, 12);                     /* past the end: the next ones begin there */
    CHECK_INT(mix_add(&down, &in, 12, &out, 0, 100, MIX_LOUDEST), 0);
}

/* The same sound in pieces of any length is the same sound. */
TEST(mix_pieces) {
    static const uint32_t rates[][2] = { { 44100, 48000 }, { 8000, 48000 }, { 192000, 48000 }, { 48000, 11025 }, { 48000, 48000 } };
    for (size_t k = 0; k < sizeof(rates) / sizeof(rates[0]); k++) {
        struct resampler whole = { .from = rates[k][0], .to = rates[k][1] }, parts = whole;
        struct frame one[SIZE];
        ramp(500);
        uint32_t made = mix_copy(&whole, &in, SIZE, &out, 0, SIZE);
        memcpy(one, to, sizeof(one));
        memset(to, 0, sizeof(to));
        uint32_t done = 0;
        for (uint64_t end = 0; done < made && end < SIZE + 3; end += 3) {
            done += mix_copy(&parts, &in, end < SIZE ? end : SIZE, &out, done, made - done);
        }
        CHECK_INT(done, made);
        CHECK(memcmp(one, to, made * sizeof(struct frame)) == 0);
    }
}

TEST(mix_samples) {
    uint8_t bytes[1 + 6 * 2];                   /* a program's samples are at any address */
    int16_t samples[6] = { 1, 2, -3, -4, 32767, 32767 };
    memset(to, 0, sizeof(to));
    memcpy(bytes + 1, samples, sizeof(samples));
    mix_from_samples(&out, SIZE - 1, bytes + 1, 2, 3);
    CHECK_INT(to[SIZE - 1].left, 1);
    CHECK_INT(to[SIZE - 1].right, 2);
    CHECK_INT(to[0].left, -3);
    memset(bytes, 0, sizeof(bytes));
    mix_to_samples(bytes + 1, 2, &out, SIZE - 1, 3);
    CHECK(memcmp(bytes + 1, samples, sizeof(samples)) == 0);
    mix_to_samples(samples, 1, &out, 0, 2);     /* one channel is the middle of two */
    CHECK_INT(samples[0], -3);
    CHECK_INT(samples[1], 32767);
    mix_from_samples(&out, 5, samples, 1, 1);
    CHECK_INT(to[5].left, -3);
    CHECK_INT(to[5].right, -3);
    mix_clear(&out, SIZE - 2, 1000);
    for (int i = 0; i < SIZE; i++) CHECK_INT(to[i].left, 0);
}
