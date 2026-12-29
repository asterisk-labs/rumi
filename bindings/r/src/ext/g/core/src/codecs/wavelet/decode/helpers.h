// Small functions that every file of the codec shares.

#ifndef GEOZL_WAVELET_DECODE_HELPERS_H
#define GEOZL_WAVELET_DECODE_HELPERS_H

#include <stddef.h>
#include <stdint.h>

// The kernels take flags as arguments and every caller gives constants, so they
// must be inlined to lose the branches.
#if defined(__GNUC__) || defined(__clang__)
#define WV_INLINE static inline __attribute__((always_inline))
#else
#define WV_INLINE static inline
#endif

// Work memory may come with any alignment. The codec starts at the next cache
// line and cuts it into pieces of whole lines.
#define WV_ALIGN 64
#define WV_ROUND_UP(n) (((n) + (WV_ALIGN - 1)) & ~(size_t)(WV_ALIGN - 1))
static inline void *wv_aligned(void *p) {
  return (uint8_t *)p + (-(uintptr_t)p & (WV_ALIGN - 1));
}

// Hands out those pieces one after another. With base NULL it only counts them.
typedef struct {
  uint8_t *base;
  size_t used;
} wv_arena;

static inline void *wv_arena_take(wv_arena *arena, size_t bytes) {
  uint8_t *p = arena->base ? arena->base + arena->used : NULL;
  arena->used += WV_ROUND_UP(bytes);
  return p;
}

static inline int wv_min(int a, int b) { return a < b ? a : b; }
static inline int wv_max(int a, int b) { return a > b ? a : b; }
static inline uint32_t wv_min_u32(uint32_t a, uint32_t b) {
  return a < b ? a : b;
}
static inline size_t wv_min_size(size_t a, size_t b) { return a < b ? a : b; }
static inline size_t wv_max_size(size_t a, size_t b) { return a > b ? a : b; }
static inline int wv_clamp(int v, int lo, int hi) {
  return v < lo ? lo : v > hi ? hi : v;
}

// The absolute value, also of INT32_MIN
static inline uint32_t wv_abs(int32_t v) {
  return v < 0 ? 0u - (uint32_t)v : (uint32_t)v;
}

// Sums that wrap instead of overflowing, which C leaves undefined
static inline int32_t wv_wrap_add(int32_t a, int32_t b) {
  return (int32_t)((uint32_t)a + (uint32_t)b);
}
static inline int32_t wv_wrap_sub(int32_t a, int32_t b) {
  return (int32_t)((uint32_t)a - (uint32_t)b);
}
static inline int32_t wv_low32(int64_t v) {
  return (int32_t)(uint32_t)(uint64_t)v;
}

// The number of the highest bit of v and of the lowest one. v is not 0.
static inline int wv_high_bit(uint32_t v) {
#if defined(__GNUC__) || defined(__clang__)
  return 31 - __builtin_clz(v);
#else
  int n = 0;
  while (v >>= 1)
    ++n;
  return n;
#endif
}
static inline int wv_low_bit(uint64_t v) {
#if defined(__GNUC__) || defined(__clang__)
  return __builtin_ctzll(v);
#else
  int n = 0;
  for (; !(v & 1); v >>= 1)
    ++n;
  return n;
#endif
}

// Brings an index outside of n samples back inside, as if a mirror stood at
// each border and the first and last samples touched it, 2 1 0 | 0 1 2.
static inline int wv_mirror(int i, int n) {
  while (i < 0 || i >= n)
    i = i < 0 ? -1 - i : 2 * n - 1 - i;
  return i;
}
// The same for the high band of the wavelet, whose sign turns at each border
static inline int wv_mirror_signed(int i, int n, int *sign) {
  *sign = 1;
  while (i < 0 || i >= n) {
    i = i < 0 ? -1 - i : 2 * n - 1 - i;
    *sign = -*sign;
  }
  return i;
}

#endif // GEOZL_WAVELET_DECODE_HELPERS_H
