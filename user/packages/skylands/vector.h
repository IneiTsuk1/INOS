/* Numbers for the renderer: a point or a colour, and four of anything at once
   (SSE, which every 64-bit processor has). */
#pragma once
#include <emmintrin.h>
#include <stdbool.h>
#include <stdint.h>

struct v3 { float x, y, z; };
#define V3(x, y, z) ((struct v3){ (x), (y), (z) })

float sqrtf(float x);           /* math.h */

static inline struct v3 add(struct v3 a, struct v3 b) { return V3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline struct v3 sub(struct v3 a, struct v3 b) { return V3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline struct v3 scale(struct v3 a, float s) { return V3(a.x * s, a.y * s, a.z * s); }
static inline float dot(struct v3 a, struct v3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline struct v3 cross(struct v3 a, struct v3 b) {
    return V3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline struct v3 unit(struct v3 a) {
    float length = sqrtf(dot(a, a));
    return length > 1e-12f ? scale(a, 1 / length) : V3(0, 1, 0);
}
static inline float mix(float a, float b, float t) { return a + (b - a) * t; }
static inline struct v3 mix3(struct v3 a, struct v3 b, float t) { return add(a, scale(sub(b, a), t)); }
static inline float smaller(float a, float b) { return a < b ? a : b; }
static inline float larger(float a, float b) { return a > b ? a : b; }
static inline float clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
/* From 0 at `from` to 1 at `to`, slow at both ends. */
static inline float smooth(float from, float to, float x) {
    float t = clamp01((x - from) / (to - from));
    return t * t * (3 - 2 * t);
}

/* Four at once. + - * / work on them as on one number, and a comparison gives a mask: all
   bits set where it is true. */
typedef float f4 __attribute__((vector_size(16)));
typedef int32_t i4 __attribute__((vector_size(16)));
struct f43 { f4 x, y, z; };

static inline f4 all(float x) { return (f4){ x, x, x, x }; }
static inline i4 all_i(int32_t x) { return (i4){ x, x, x, x }; }
static inline f4 least4(f4 a, f4 b) { return (f4)_mm_min_ps((__m128)a, (__m128)b); }
static inline f4 most4(f4 a, f4 b) { return (f4)_mm_max_ps((__m128)a, (__m128)b); }
static inline f4 between4(f4 x, float low, float high) { return most4(all(low), least4(x, all(high))); }
static inline f4 root4(f4 x) { return (f4)_mm_sqrt_ps((__m128)x); }
static inline f4 choose4(i4 mask, f4 yes, f4 no) { return (f4)((mask & (i4)yes) | (~mask & (i4)no)); }
static inline int bits4(i4 mask) { return _mm_movemask_ps((__m128)mask); }
static inline i4 whole4(f4 x) { return (i4)_mm_cvttps_epi32((__m128)x); }
static inline f4 float4(i4 x) { return (f4)_mm_cvtepi32_ps((__m128i)x); }
/* The largest whole number that is not above x. */
static inline i4 floor4(f4 x) {
    i4 i = whole4(x);
    return i + (i4)(float4(i) > x);             /* a mask is -1 */
}
static inline f4 mix4(f4 a, f4 b, f4 t) { return a + (b - a) * t; }
static inline struct f43 all3(struct v3 a) { return (struct f43){ all(a.x), all(a.y), all(a.z) }; }
static inline struct f43 add43(struct f43 a, struct f43 b) { return (struct f43){ a.x + b.x, a.y + b.y, a.z + b.z }; }
static inline struct f43 scale43(struct f43 a, f4 s) { return (struct f43){ a.x * s, a.y * s, a.z * s }; }
static inline struct f43 mix43(struct f43 a, struct f43 b, f4 t) {
    return (struct f43){ mix4(a.x, b.x, t), mix4(a.y, b.y, t), mix4(a.z, b.z, t) };
}
static inline f4 dot43(struct f43 a, struct f43 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline struct f43 unit43(struct f43 a) { return scale43(a, all(1) / root4(dot43(a, a) + all(1e-20f))); }
static inline struct f43 choose43(i4 mask, struct f43 yes, struct f43 no) {
    return (struct f43){ choose4(mask, yes.x, no.x), choose4(mask, yes.y, no.y), choose4(mask, yes.z, no.z) };
}
