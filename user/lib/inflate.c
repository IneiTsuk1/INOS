#include <stdbool.h>
#include "inflate.h"

#define MAX_BITS 15                     /* the longest code */
#define LITERALS 288
#define DISTANCES 30

struct stream {
    const uint8_t *in;
    size_t length, at;
    uint8_t *out;
    size_t room, done;
    uint32_t bits;                      /* read but not used yet, the first one lowest */
    int count;
    bool bad;                           /* it ended too early */
};

static uint32_t take(struct stream *s, int count) {
    while (s->count < count) {
        if (s->at == s->length) {
            s->bad = true;
            return 0;
        }
        s->bits |= (uint32_t)s->in[s->at++] << s->count;
        s->count += 8;
    }
    uint32_t value = s->bits & ((1u << count) - 1);
    s->bits >>= count;
    s->count -= count;
    return value;
}

/* A Huffman code: how many codes have each length, and the symbols in the
   order of their codes. */
struct codes { uint16_t count[MAX_BITS + 1], symbol[LITERALS]; };

/* False if the lengths make more codes than there can be. */
static bool make_codes(struct codes *c, const uint8_t *lengths, int symbols) {
    uint16_t start[MAX_BITS + 2] = { 0 };
    int left = 1;
    for (int i = 0; i <= MAX_BITS; i++) c->count[i] = 0;
    for (int i = 0; i < symbols; i++) c->count[lengths[i]]++;
    c->count[0] = 0;
    for (int i = 1; i <= MAX_BITS; i++) {
        left = left * 2 - c->count[i];
        if (left < 0) return false;
        start[i + 1] = (uint16_t)(start[i] + c->count[i]);
    }
    for (int i = 0; i < symbols; i++) if (lengths[i]) c->symbol[start[lengths[i]]++] = (uint16_t)i;
    return true;
}

/* The next symbol, or -1. */
static int next_symbol(struct stream *s, const struct codes *c) {
    int code = 0, first = 0, index = 0;
    for (int length = 1; length <= MAX_BITS; length++) {
        code |= (int)take(s, 1);
        if (s->bad) return -1;
        int count = c->count[length];
        if (code - first < count) return c->symbol[index + code - first];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

/* A block's literals, and copies of what came before. */
static bool unpack_block(struct stream *s, const struct codes *literals, const struct codes *distances) {
    static const uint16_t length_from[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83,
                                              99, 115, 131, 163, 195, 227, 258 };
    static const uint8_t length_bits[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const uint16_t distance_from[DISTANCES] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513,
                                                       769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    for (;;) {
        int symbol = next_symbol(s, literals);
        if (symbol < 0) return false;
        if (symbol == 256) return true;
        if (symbol < 256) {
            if (s->done == s->room) return false;
            s->out[s->done++] = (uint8_t)symbol;
            continue;
        }
        symbol -= 257;
        if (symbol >= 29) return false;
        size_t length = length_from[symbol] + take(s, length_bits[symbol]);
        int far = next_symbol(s, distances);
        if (far < 0 || far >= DISTANCES) return false;
        size_t distance = distance_from[far] + take(s, far < 2 ? 0 : far / 2 - 1);
        if (s->bad || distance > s->done || length > s->room - s->done) return false;
        for (; length > 0; length--, s->done++) s->out[s->done] = s->out[s->done - distance];
    }
}

static bool fixed_block(struct stream *s) {
    uint8_t lengths[LITERALS];
    struct codes literals, distances;
    for (int i = 0; i < LITERALS; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    make_codes(&literals, lengths, LITERALS);
    for (int i = 0; i < DISTANCES; i++) lengths[i] = 5;
    make_codes(&distances, lengths, DISTANCES);
    return unpack_block(s, &literals, &distances);
}

/* The codes come first, packed themselves. */
static bool dynamic_block(struct stream *s) {
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t lengths[LITERALS + 32] = { 0 };
    struct codes literals, distances;
    int first = (int)take(s, 5) + 257, second = (int)take(s, 5) + 1, given = (int)take(s, 4) + 4;
    if (first > 286 || second > DISTANCES) return false;
    for (int i = 0; i < given; i++) lengths[order[i]] = (uint8_t)take(s, 3);
    if (s->bad || !make_codes(&literals, lengths, 19)) return false;
    for (int i = 0; i < first + second; ) {
        int symbol = next_symbol(s, &literals), times = 1;
        uint8_t value = 0;
        if (symbol < 0) return false;
        if (symbol < 16) value = (uint8_t)symbol;
        else if (symbol == 16) {
            if (i == 0) return false;
            value = lengths[i - 1];
            times = 3 + (int)take(s, 2);
        } else times = symbol == 17 ? 3 + (int)take(s, 3) : 11 + (int)take(s, 7);
        if (s->bad || times > first + second - i) return false;
        while (times-- > 0) lengths[i++] = value;
    }
    return lengths[256] != 0 && make_codes(&literals, lengths, first) && make_codes(&distances, lengths + first, second) &&
           unpack_block(s, &literals, &distances);
}

static bool stored_block(struct stream *s) {
    s->bits = 0;                        /* from the next whole byte on */
    s->count = 0;
    uint32_t length = take(s, 16), inverse = take(s, 16);
    if (s->bad || length != (inverse ^ 0xFFFF) || length > s->length - s->at || length > s->room - s->done) return false;
    for (; length > 0; length--) s->out[s->done++] = s->in[s->at++];
    return true;
}

bool zlib_unpack(const uint8_t *in, size_t length, uint8_t *out, size_t room) {
    if (length < 6 || (in[0] & 15) != 8 || (in[0] << 8 | in[1]) % 31 != 0 || (in[1] & 32)) return false;
    struct stream s = { .in = in, .length = length, .at = 2, .out = out, .room = room };
    for (bool last = false; !last; ) {
        last = take(&s, 1);
        uint32_t kind = take(&s, 2);
        if (s.bad || kind == 3) return false;
        if (!(kind == 0 ? stored_block(&s) : kind == 1 ? fixed_block(&s) : dynamic_block(&s))) return false;
    }
    /* Adler-32, of what came out. */
    uint32_t a = 1, b = 0, sum = 0;
    for (size_t i = 0; i < s.done; i++) {
        a = (a + out[i]) % 65521;
        b = (b + a) % 65521;
    }
    s.count = 0;
    s.bits = 0;
    for (int i = 0; i < 4; i++) sum = sum << 8 | take(&s, 8);
    return !s.bad && s.done == room && sum == (b << 16 | a);
}
