#include "aes.h"

/* Bit slicing: the 512 bits of four blocks are laid out as eight words, the first
   with bit 0 of all 64 bytes, the second with bit 1, and so on. One XOR or AND then
   works on 64 bytes, and the S-box, which is arithmetic in GF(2^8), becomes a circuit
   of them (the smallest known: Boyar and Peralta, 2009). The order of the bits is the
   one of BearSSL's aes_ct64: byte (row, column) of block b is at bit 16 * row +
   4 * column + b of a word. */

static void swap_bits(uint64_t *x, uint64_t *y, uint64_t low, int by) {
    uint64_t a = *x, b = *y;
    *x = (a & low) | (b & low) << by;
    *y = (a & ~low) >> by | (b & ~low);
}

/* From words that hold bytes to words that hold a bit of each, and back. */
static void transpose(uint64_t q[8]) {
    for (int i = 0; i < 8; i += 2) swap_bits(&q[i], &q[i + 1], 0x5555555555555555, 1);
    for (int i = 0; i < 8; i += 4) {
        swap_bits(&q[i], &q[i + 2], 0x3333333333333333, 2);
        swap_bits(&q[i + 1], &q[i + 3], 0x3333333333333333, 2);
    }
    for (int i = 0; i < 4; i++) swap_bits(&q[i], &q[i + 4], 0x0F0F0F0F0F0F0F0F, 4);
}

static uint32_t get32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i);
}

/* Spread a word's four bytes over 64 bits, one in each two. */
static uint64_t spread(uint32_t w) {
    uint64_t x = w;
    x = (x | x << 16) & 0x0000FFFF0000FFFF;
    return (x | x << 8) & 0x00FF00FF00FF00FF;
}

static uint32_t gather(uint64_t x) {
    x &= 0x00FF00FF00FF00FF;
    x = (x | x >> 8) & 0x0000FFFF0000FFFF;
    return (uint32_t)(x | x >> 16);
}

/* One block and its two words, before transpose. */
static void take_block(const uint8_t *in, uint64_t *low, uint64_t *high) {
    *low = spread(get32(in)) | spread(get32(in + 8)) << 8;
    *high = spread(get32(in + 4)) | spread(get32(in + 12)) << 8;
}

static void give_block(uint8_t *out, uint64_t low, uint64_t high) {
    put32(out, gather(low));
    put32(out + 4, gather(high));
    put32(out + 8, gather(low >> 8));
    put32(out + 12, gather(high >> 8));
}

/* ---- The S-box ------------------------------------------------------------------- */

static void substitute(uint64_t q[8]) {
    uint64_t x0 = q[7], x1 = q[6], x2 = q[5], x3 = q[4], x4 = q[3], x5 = q[2], x6 = q[1], x7 = q[0];

    uint64_t y14 = x3 ^ x5, y13 = x0 ^ x6, y9 = x0 ^ x3, y8 = x0 ^ x5;
    uint64_t t0 = x1 ^ x2, y1 = t0 ^ x7, y4 = y1 ^ x3, y12 = y13 ^ y14;
    uint64_t y2 = y1 ^ x0, y5 = y1 ^ x6, y3 = y5 ^ y8, t1 = x4 ^ y12;
    uint64_t y15 = t1 ^ x5, y20 = t1 ^ x1, y6 = y15 ^ x7, y10 = y15 ^ t0;
    uint64_t y11 = y20 ^ y9, y7 = x7 ^ y11, y17 = y10 ^ y11, y19 = y10 ^ y8;
    uint64_t y16 = t0 ^ y11, y21 = y13 ^ y16, y18 = x0 ^ y16;

    uint64_t t2 = y12 & y15, t3 = y3 & y6, t4 = t3 ^ t2, t5 = y4 & x7, t6 = t5 ^ t2;
    uint64_t t7 = y13 & y16, t8 = y5 & y1, t9 = t8 ^ t7, t10 = y2 & y7, t11 = t10 ^ t7;
    uint64_t t12 = y9 & y11, t13 = y14 & y17, t14 = t13 ^ t12, t15 = y8 & y10, t16 = t15 ^ t12;
    uint64_t t17 = t4 ^ t14, t18 = t6 ^ t16, t19 = t9 ^ t14, t20 = t11 ^ t16;
    uint64_t t21 = t17 ^ y20, t22 = t18 ^ y19, t23 = t19 ^ y21, t24 = t20 ^ y18;

    uint64_t t25 = t21 ^ t22, t26 = t21 & t23, t27 = t24 ^ t26, t28 = t25 & t27;
    uint64_t t29 = t28 ^ t22, t30 = t23 ^ t24, t31 = t22 ^ t26, t32 = t31 & t30;
    uint64_t t33 = t32 ^ t24, t34 = t23 ^ t33, t35 = t27 ^ t33, t36 = t24 & t35;
    uint64_t t37 = t36 ^ t34, t38 = t27 ^ t36, t39 = t29 & t38, t40 = t25 ^ t39;
    uint64_t t41 = t40 ^ t37, t42 = t29 ^ t33, t43 = t29 ^ t40, t44 = t33 ^ t37, t45 = t42 ^ t41;

    uint64_t z0 = t44 & y15, z1 = t37 & y6, z2 = t33 & x7, z3 = t43 & y16, z4 = t40 & y1, z5 = t29 & y7;
    uint64_t z6 = t42 & y11, z7 = t45 & y17, z8 = t41 & y10, z9 = t44 & y12, z10 = t37 & y3, z11 = t33 & y4;
    uint64_t z12 = t43 & y13, z13 = t40 & y5, z14 = t29 & y2, z15 = t42 & y9, z16 = t45 & y14, z17 = t41 & y8;

    uint64_t t46 = z15 ^ z16, t47 = z10 ^ z11, t48 = z5 ^ z13, t49 = z9 ^ z10, t50 = z2 ^ z12, t51 = z2 ^ z5;
    uint64_t t52 = z7 ^ z8, t53 = z0 ^ z3, t54 = z6 ^ z7, t55 = z16 ^ z17, t56 = z12 ^ t48, t57 = t50 ^ t53;
    uint64_t t58 = z4 ^ t46, t59 = z3 ^ t54, t60 = t46 ^ t57, t61 = z14 ^ t57, t62 = t52 ^ t58, t63 = t49 ^ t58;
    uint64_t t64 = z4 ^ t59, t65 = t61 ^ t62, t66 = z1 ^ t63;
    uint64_t s0 = t59 ^ t63, s6 = t56 ^ ~t62, s7 = t48 ^ ~t60, t67 = t64 ^ t65;
    uint64_t s3 = t53 ^ t66, s4 = t51 ^ t66, s5 = t47 ^ t65, s1 = t64 ^ ~s3, s2 = t55 ^ ~t67;

    q[7] = s0; q[6] = s1; q[5] = s2; q[4] = s3; q[3] = s4; q[2] = s5; q[1] = s6; q[0] = s7;
}

/* The S-box is "the inverse, then a linear step L with a constant". Going back is
   L^-1, inverse, and the inverse is its own opposite: so L^-1, S-box, L^-1. */
static void undo_linear(uint64_t q[8]) {
    uint64_t q0 = ~q[0], q1 = ~q[1], q2 = q[2], q3 = q[3], q4 = q[4], q5 = ~q[5], q6 = ~q[6], q7 = q[7];
    q[7] = q1 ^ q4 ^ q6;
    q[6] = q0 ^ q3 ^ q5;
    q[5] = q7 ^ q2 ^ q4;
    q[4] = q6 ^ q1 ^ q3;
    q[3] = q5 ^ q0 ^ q2;
    q[2] = q4 ^ q7 ^ q1;
    q[1] = q3 ^ q6 ^ q0;
    q[0] = q2 ^ q5 ^ q7;
}

static void unsubstitute(uint64_t q[8]) {
    undo_linear(q);
    substitute(q);
    undo_linear(q);
}

/* ---- The other steps ---------------------------------------------------------------- */

static void shift_rows(uint64_t q[8]) {
    for (int i = 0; i < 8; i++) {
        uint64_t x = q[i];
        q[i] = (x & 0x000000000000FFFF) | (x & 0x00000000FFF00000) >> 4 | (x & 0x00000000000F0000) << 12 |
               (x & 0x0000FF0000000000) >> 8 | (x & 0x000000FF00000000) << 8 |
               (x & 0xF000000000000000) >> 12 | (x & 0x0FFF000000000000) << 4;
    }
}

static void unshift_rows(uint64_t q[8]) {
    for (int i = 0; i < 8; i++) {
        uint64_t x = q[i];
        q[i] = (x & 0x000000000000FFFF) | (x & 0x000000000FFF0000) << 4 | (x & 0x00000000F0000000) >> 12 |
               (x & 0x000000FF00000000) << 8 | (x & 0x0000FF0000000000) >> 8 |
               (x & 0x000F000000000000) << 12 | (x & 0xFFF0000000000000) >> 4;
    }
}

static uint64_t rotate32(uint64_t x) { return x << 32 | x >> 32; }
static uint64_t rotate16(uint64_t x) { return x << 48 | x >> 16; }      /* one row on */

/* Each row becomes 2 * itself + 3 * the next + the two after. */
static void mix_columns(uint64_t q[8]) {
    uint64_t r[8], both[8];
    for (int i = 0; i < 8; i++) {
        r[i] = rotate16(q[i]);
        both[i] = q[i] ^ r[i];
    }
    uint64_t top = both[7];
    for (int i = 7; i >= 0; i--) {
        uint64_t twice = (i ? both[i - 1] : 0) ^ (i == 0 || i == 1 || i == 3 || i == 4 ? top : 0);
        q[i] = twice ^ r[i] ^ rotate32(both[i]);
    }
}

/* The inverse matrix is the matrix, times one with 5 and 4 in it: so add 4 * (this +
   the row two on) to each row, and then mix. */
static void unmix_columns(uint64_t q[8]) {
    uint64_t u[8];
    for (int i = 0; i < 8; i++) u[i] = q[i] ^ rotate32(q[i]);
    for (int times = 0; times < 2; times++) {
        uint64_t top = u[7];
        for (int i = 7; i >= 0; i--) u[i] = (i ? u[i - 1] : 0) ^ (i == 0 || i == 1 || i == 3 || i == 4 ? top : 0);
    }
    for (int i = 0; i < 8; i++) q[i] ^= u[i];
    mix_columns(q);
}

static void add_key(uint64_t q[8], const uint64_t key[8]) {
    for (int i = 0; i < 8; i++) q[i] ^= key[i];
}

/* ---- Keys ------------------------------------------------------------------------------- */

/* The S-box on the four bytes of a word. */
static uint32_t substitute_word(uint32_t w) {
    uint64_t q[8] = { w };
    transpose(q);
    substitute(q);
    transpose(q);
    return (uint32_t)q[0];
}

bool aes_set_key(struct aes_key *k, const uint8_t *key, size_t bytes) {
    static const uint8_t constants[] = { 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36 };
    uint32_t w[60];
    if (bytes != 16 && bytes != 32) return false;
    int n = (int)bytes / 4;
    k->rounds = n + 6;
    for (int i = 0; i < n; i++) w[i] = get32(key + 4 * i);
    for (int i = n; i < 4 * (k->rounds + 1); i++) {
        uint32_t t = w[i - 1];
        if (i % n == 0) t = substitute_word(t << 24 | t >> 8) ^ constants[i / n - 1];
        else if (n > 6 && i % n == 4) t = substitute_word(t);
        w[i] = w[i - n] ^ t;
    }
    for (int r = 0; r <= k->rounds; r++) {
        uint8_t block[AES_BLOCK];
        uint64_t *q = k->round[r];
        for (int i = 0; i < 4; i++) put32(block + 4 * i, w[4 * r + i]);
        for (int b = 0; b < 4; b++) take_block(block, &q[b], &q[b + 4]);    /* the same for all four */
        transpose(q);
    }
    __builtin_memset(w, 0, sizeof(w));
    __asm__ volatile("" : : "r"(w) : "memory");         /* or the compiler leaves that out */
    return true;
}

/* ---- Blocks ------------------------------------------------------------------------------- */

void aes_encrypt4(const struct aes_key *k, uint8_t blocks[4 * AES_BLOCK]) {
    uint64_t q[8];
    for (int b = 0; b < 4; b++) take_block(blocks + b * AES_BLOCK, &q[b], &q[b + 4]);
    transpose(q);
    add_key(q, k->round[0]);
    for (int r = 1; r < k->rounds; r++) {
        substitute(q);
        shift_rows(q);
        mix_columns(q);
        add_key(q, k->round[r]);
    }
    substitute(q);
    shift_rows(q);
    add_key(q, k->round[k->rounds]);
    transpose(q);
    for (int b = 0; b < 4; b++) give_block(blocks + b * AES_BLOCK, q[b], q[b + 4]);
}

void aes_decrypt4(const struct aes_key *k, uint8_t blocks[4 * AES_BLOCK]) {
    uint64_t q[8];
    for (int b = 0; b < 4; b++) take_block(blocks + b * AES_BLOCK, &q[b], &q[b + 4]);
    transpose(q);
    add_key(q, k->round[k->rounds]);
    for (int r = k->rounds - 1; r > 0; r--) {
        unshift_rows(q);
        unsubstitute(q);
        add_key(q, k->round[r]);
        unmix_columns(q);
    }
    unshift_rows(q);
    unsubstitute(q);
    add_key(q, k->round[0]);
    transpose(q);
    for (int b = 0; b < 4; b++) give_block(blocks + b * AES_BLOCK, q[b], q[b + 4]);
}

/* ---- XTS ------------------------------------------------------------------------------------- */

bool aes_xts_set_key(struct aes_xts *x, const uint8_t *key, size_t bytes) {
    return (bytes == 32 || bytes == 64) && aes_set_key(&x->data, key, bytes / 2) &&
           aes_set_key(&x->tweak, key + bytes / 2, bytes / 2);
}

static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }
static void put64(uint8_t *p, uint64_t v) {
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

void aes_xts_sector(const struct aes_xts *x, bool encrypt, uint64_t number, uint8_t *data, size_t bytes) {
    uint8_t work[4 * AES_BLOCK] = { 0 };
    put64(work, number);
    aes_encrypt4(&x->tweak, work);
    uint64_t low = get64(work), high = get64(work + 8);
    for (size_t at = 0; at < bytes; at += sizeof(work)) {
        size_t n = (bytes - at) / AES_BLOCK;
        if (n > 4) n = 4;
        uint64_t mask[8];
        for (size_t b = 0; b < n; b++) {
            mask[2 * b] = low;
            mask[2 * b + 1] = high;
            uint64_t carry = high >> 63;                /* times x, in GF(2^128) */
            high = high << 1 | low >> 63;
            low = low << 1 ^ (0x87 & -carry);
            put64(work + b * 16, get64(data + at + b * 16) ^ mask[2 * b]);
            put64(work + b * 16 + 8, get64(data + at + b * 16 + 8) ^ mask[2 * b + 1]);
        }
        if (encrypt) aes_encrypt4(&x->data, work);
        else aes_decrypt4(&x->data, work);
        for (size_t b = 0; b < n; b++) {
            put64(data + at + b * 16, get64(work + b * 16) ^ mask[2 * b]);
            put64(data + at + b * 16 + 8, get64(work + b * 16 + 8) ^ mask[2 * b + 1]);
        }
    }
}
