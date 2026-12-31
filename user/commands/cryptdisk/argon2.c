/* Argon2 (RFC 9106), with BLAKE2b (RFC 7693) in it. The lanes are filled one after
   another, not at the same time. */
#include "hash.h"
#include "libc.h"

static uint64_t right(uint64_t x, int n) { return x >> n | x << (64 - n); }
static uint64_t get64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
    return v;
}
static void put(uint8_t *p, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> 8 * i);
}

/* ---- BLAKE2b ------------------------------------------------------------------------- */

struct blake {
    uint64_t h[8], length;
    uint8_t block[128];
    size_t used, bytes;
};

static const uint64_t IV[8] = { 0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
                                0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179 };

static void blake_block(struct blake *b, bool last) {
    static const uint8_t order[10][16] = {
        { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 }, { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
        { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 }, { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
        { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 }, { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
        { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 }, { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
        { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 }, { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
    };
    static const uint8_t mixes[8][4] = { { 0, 4, 8, 12 }, { 1, 5, 9, 13 }, { 2, 6, 10, 14 }, { 3, 7, 11, 15 },
                                         { 0, 5, 10, 15 }, { 1, 6, 11, 12 }, { 2, 7, 8, 13 }, { 3, 4, 9, 14 } };
    uint64_t v[16], m[16];
    for (int i = 0; i < 16; i++) m[i] = get64(b->block + 8 * i);
    for (int i = 0; i < 8; i++) {
        v[i] = b->h[i];
        v[i + 8] = IV[i];
    }
    v[12] ^= b->length;
    if (last) v[14] = ~v[14];
    for (int round = 0; round < 12; round++) {
        const uint8_t *s = order[round % 10];
        for (int i = 0; i < 8; i++) {
            uint64_t *a = &v[mixes[i][0]], *c = &v[mixes[i][1]], *d = &v[mixes[i][2]], *e = &v[mixes[i][3]];
            *a += *c + m[s[2 * i]];
            *e = right(*e ^ *a, 32);
            *d += *e;
            *c = right(*c ^ *d, 24);
            *a += *c + m[s[2 * i + 1]];
            *e = right(*e ^ *a, 16);
            *d += *e;
            *c = right(*c ^ *d, 63);
        }
    }
    for (int i = 0; i < 8; i++) b->h[i] ^= v[i] ^ v[i + 8];
}

static void blake_begin(struct blake *b, size_t bytes) {
    memcpy(b->h, IV, sizeof(IV));
    b->h[0] ^= 0x01010000 ^ bytes;
    b->length = b->used = 0;
    b->bytes = bytes;
}

static void blake_add(struct blake *b, const void *data, size_t length) {
    const uint8_t *from = data;
    while (length > 0) {
        if (b->used == sizeof(b->block)) {              /* full, and not the last */
            b->length += b->used;
            blake_block(b, false);
            b->used = 0;
        }
        size_t n = sizeof(b->block) - b->used;
        if (n > length) n = length;
        memcpy(b->block + b->used, from, n);
        b->used += n;
        from += n;
        length -= n;
    }
}

static void blake_number(struct blake *b, uint32_t n) {
    uint8_t le[4];
    put(le, n, 4);
    blake_add(b, le, 4);
}

static void blake_end(struct blake *b, uint8_t *out) {
    b->length += b->used;
    memset(b->block + b->used, 0, sizeof(b->block) - b->used);
    blake_block(b, true);
    for (size_t i = 0; i < b->bytes; i++) out[i] = (uint8_t)(b->h[i / 8] >> 8 * (i % 8));
}

/* H': a hash of any length (3.3). */
static void long_hash(const uint8_t *data, size_t length, uint8_t *out, size_t bytes) {
    struct blake b;
    uint8_t v[64];
    blake_begin(&b, bytes < 64 ? bytes : 64);
    blake_number(&b, (uint32_t)bytes);
    blake_add(&b, data, length);
    if (bytes <= 64) {
        blake_end(&b, out);
        return;
    }
    blake_end(&b, v);
    for (;;) {
        memcpy(out, v, 32);
        out += 32;
        bytes -= 32;
        blake_begin(&b, bytes <= 64 ? bytes : 64);
        blake_add(&b, v, 64);
        if (bytes <= 64) break;
        blake_end(&b, v);
    }
    blake_end(&b, out);
}

/* ---- The memory ------------------------------------------------------------------------- */

struct block { uint64_t v[128]; };                      /* 1 KiB */
#define SLICES 4

static void mix(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) {
#define M(x, y) ((x) + (y) + 2 * (uint64_t)(uint32_t)(x) * (uint32_t)(y))
    *a = M(*a, *b);
    *d = right(*d ^ *a, 32);
    *c = M(*c, *d);
    *b = right(*b ^ *c, 24);
    *a = M(*a, *b);
    *d = right(*d ^ *a, 16);
    *c = M(*c, *d);
    *b = right(*b ^ *c, 63);
#undef M
}

/* P: 16 words, two of them at each of 8 places that are `step` apart. */
static void permute(uint64_t *at, size_t step) {
    uint64_t *v[16];
    for (int i = 0; i < 16; i++) v[i] = at + (size_t)(i / 2) * step + i % 2;
    for (int i = 0; i < 4; i++) mix(v[i], v[i + 4], v[i + 8], v[i + 12]);
    for (int i = 0; i < 4; i++) mix(v[i], v[4 + (i + 1) % 4], v[8 + (i + 2) % 4], v[12 + (i + 3) % 4]);
}

/* G: out = (with `add`: out ^) what x and y make. */
static void compress(const struct block *x, const struct block *y, struct block *out, bool add) {
    struct block r, z;
    for (int i = 0; i < 128; i++) r.v[i] = x->v[i] ^ y->v[i];
    z = r;
    for (int i = 0; i < 8; i++) permute(&z.v[16 * i], 2);
    for (int i = 0; i < 8; i++) permute(&z.v[2 * i], 16);
    for (int i = 0; i < 128; i++) out->v[i] = (add ? out->v[i] : 0) ^ r.v[i] ^ z.v[i];
}

struct work {
    struct block *memory;
    uint32_t lanes, lane_length, segment, times, blocks;
    enum argon2_kind kind;
};

/* A quarter of one lane, in one pass. */
static void fill(const struct work *w, uint32_t pass, uint32_t lane, uint32_t slice) {
    bool apart = w->kind == ARGON2I || (pass == 0 && slice < SLICES / 2);      /* places that do not depend on the secret */
    struct block input = { { 0 } }, addresses;
    static const struct block zero;
    if (apart) {
        const uint64_t what[] = { pass, lane, slice, w->blocks, w->times, (uint64_t)w->kind };
        memcpy(input.v, what, sizeof(what));
    }
    struct block *mine = w->memory + (size_t)lane * w->lane_length;
    for (uint32_t i = 0; i < w->segment; i++) {
        if (apart && i % 128 == 0) {
            input.v[6]++;
            compress(&zero, &input, &addresses, false);
            compress(&zero, &addresses, &addresses, false);
        }
        if (pass == 0 && slice == 0 && i < 2) continue;            /* those are made already */
        uint32_t column = slice * w->segment + i, before = column ? column - 1 : w->lane_length - 1;
        uint64_t random = apart ? addresses.v[i % 128] : mine[before].v[0];
        uint32_t from = pass == 0 && slice == 0 ? lane : (uint32_t)(random >> 32) % w->lanes;
        /* How many blocks there are to choose from: what is finished, and of this
           lane also what this segment has so far. */
        uint32_t finished = pass == 0 ? slice * w->segment : w->lane_length - w->segment;
        uint32_t area = from == lane ? finished + i - 1 : finished - (i == 0 ? 1 : 0);
        uint64_t x = (uint32_t)random;
        x = x * x >> 32;
        uint32_t back = area - 1 - (uint32_t)(area * x >> 32);
        uint32_t start = pass == 0 || slice == SLICES - 1 ? 0 : (slice + 1) * w->segment;
        const struct block *other = w->memory + (size_t)from * w->lane_length + (start + back) % w->lane_length;
        compress(&mine[before], other, &mine[column], pass > 0);
    }
}

bool argon2(enum argon2_kind kind, uint32_t times, uint32_t kib, uint32_t lanes, const void *secret, size_t secret_length,
            const uint8_t *salt, size_t salt_length, uint8_t *out, size_t length) {
    if (times == 0 || lanes == 0 || lanes > 255 || kib < 8 * lanes || kib > UINT32_MAX / 2 || length < 4) return false;
    struct work w = { .kind = kind, .times = times, .lanes = lanes, .segment = kib / (SLICES * lanes) };
    w.lane_length = w.segment * SLICES;
    w.blocks = w.lane_length * lanes;
    size_t bytes = (size_t)w.lane_length * lanes * sizeof(struct block);
    w.memory = malloc(bytes);
    if (w.memory == NULL) return false;
    uint8_t first[72], made[1024];
    struct blake b;
    blake_begin(&b, 64);
    const uint32_t numbers[] = { lanes, (uint32_t)length, kib, times, 0x13, (uint32_t)kind, (uint32_t)secret_length };
    for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++) blake_number(&b, numbers[i]);
    blake_add(&b, secret, secret_length);
    blake_number(&b, (uint32_t)salt_length);
    blake_add(&b, salt, salt_length);
    blake_number(&b, 0);                                /* no key, and nothing else */
    blake_number(&b, 0);
    blake_end(&b, first);
    for (uint32_t lane = 0; lane < lanes; lane++) {
        for (uint32_t i = 0; i < 2; i++) {
            put(first + 64, i, 4);
            put(first + 68, lane, 4);
            long_hash(first, sizeof(first), made, sizeof(made));
            for (int k = 0; k < 128; k++) w.memory[(size_t)lane * w.lane_length + i].v[k] = get64(made + 8 * k);
        }
    }
    for (uint32_t pass = 0; pass < times; pass++) {
        for (uint32_t slice = 0; slice < SLICES; slice++) {
            for (uint32_t lane = 0; lane < lanes; lane++) fill(&w, pass, lane, slice);
        }
    }
    struct block last = w.memory[w.lane_length - 1];
    for (uint32_t lane = 1; lane < lanes; lane++) {
        for (int k = 0; k < 128; k++) last.v[k] ^= w.memory[(size_t)lane * w.lane_length + w.lane_length - 1].v[k];
    }
    for (int k = 0; k < 128; k++) put(made + 8 * k, last.v[k], 8);
    long_hash(made, sizeof(made), out, length);
    wipe(w.memory, bytes);
    free(w.memory);
    wipe(first, sizeof(first));
    wipe(made, sizeof(made));
    wipe(&last, sizeof(last));
    wipe(&b, sizeof(b));
    return true;
}
