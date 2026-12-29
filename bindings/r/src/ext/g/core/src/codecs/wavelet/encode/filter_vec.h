// The kernels of filter.c in vectors. vec_each.h includes this file once for
// every instruction set, and fit_kernels says what each function does.

#include "codecs/wavelet/decode/filter_parts.h"

// The same features as find_features in filter.c, for 16 samples at a time.
// None of them is -32768, so that two products fit in 32 bits.
KERNEL void X(features)(int16_t (*v)[CHUNK], const wv_filter_plane *p,
                        ptrdiff_t at, ptrdiff_t stride, int n,
                        const wv_filter_params *f) {
  const wv_filter_rows r = wv_filter_rows_at(p, at, stride);
  const V least = v_set16(-INT16_MAX), tau = v_set16(f->tau), one = v_set16(1);
  const int wide = p->kind == WV_WIDE;
  for (int x = 0; x < n; x += 16) {
    const V c = wide ? v_zero() : v_load(r.low[WV_FILTER_REACH] + x);
    for (int i = 0; i < WV_FILTER_PAIRS; ++i) {
      V near = v_zero();
      const V a = X(pair)(&near, &r, x, i, c, tau, one, wide);
      v_store(v[i] + x, v_max_s16(a, least));
      v_store(v[WV_FILTER_PAIRS + i] + x, near);
    }
    for (int i = 0; i < 3 * f->crossPlanes; ++i)
      v_store(v[2 * WV_FILTER_PAIRS + i] + x,
              v_max_s16(X(cross)(p + 1, i, at + x, stride), least));
  }
}

// Every lane of the products adds the pairs of 2 samples in 16. So does s here,
// and most is the largest sum of squares of any feature in any lane.
KERNEL int X(fits)(int16_t (*v)[BIN_ROOM], int count, int from, int to) {
  V most = v_zero();
  for (int i = 0; i < count; ++i) {
    V s = v_zero();
    for (int x = from; x < to; x += 16) {
      const V a = v_load(v[i] + x);
      s = v_add32(s, v_shr32(v_madd(v_zero(), a, a), 8));
    }
    most = v_max_s32(most, s);
  }
  return v_most_s32(most) <= SQUARES_LIMIT;
}

// Adds the products of features i and i + 1 with those from j to j + 3
HELPER void X(products_of_two)(int64_t (*sum)[FEATURE_ROWS],
                               int16_t (*v)[BIN_ROOM], int i, int j, int from,
                               int to) {
  V s0 = v_zero(), s1 = s0, s2 = s0, s3 = s0, t0 = s0, t1 = s0, t2 = s0;
  V t3 = s0;
  for (int x = from; x < to; x += 16) {
    const V p = v_load(v[i] + x), q = v_load(v[i + 1] + x);
#define STEP(b)                                                                \
  {                                                                            \
    const V r = v_load(v[j + b] + x);                                          \
    s##b = v_madd(s##b, p, r);                                                 \
    t##b = v_madd(t##b, q, r);                                                 \
  }
    STEP(0) STEP(1) STEP(2) STEP(3)
#undef STEP
  }
  const V all[2][4] = {{s0, s1, s2, s3}, {t0, t1, t2, t3}};
  for (int a = 0; a < 2; ++a)
    for (int b = 0; b < 4; ++b) {
      int32_t lane[8];
      v_store(lane, all[a][b]);
      for (int k = 0; k < 8; ++k)
        sum[i + a][j + b] += lane[k];
    }
}

KERNEL void X(products)(int64_t (*sum)[FEATURE_ROWS], int16_t (*v)[BIN_ROOM],
                        int count, int from, int to) {
  for (int i = 0; i < count; i += 2)
    for (int j = i & ~3; j < count; j += 4)
      X(products_of_two)(sum, v, i, j, from, to);
}

static const fit_kernels X(fit_kernels_of) = {X(features), X(products),
                                              X(fits)};
