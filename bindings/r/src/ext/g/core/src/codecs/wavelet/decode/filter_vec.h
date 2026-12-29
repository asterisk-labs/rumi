// The kernels of filter.c in vectors, 16 samples at a time, part of that file.

#include "codecs/wavelet/decode/filter_parts.h"

KERNEL void X(round)(int16_t *plane, const int32_t *samples, int rows, int cols,
                     int shift, int32_t range[2]) {
  const V half = v_set32(1 << (shift - 1));
  V least = v_set32(samples[0]), most = least;
  for (int y = 0; y < rows; ++y) {
    for (int x = 0; x < cols; x += 16) {
      const V a = v_load(samples + x), b = v_load(samples + x + 8);
      least = v_min_s32(least, v_min_s32(a, b));
      most = v_max_s32(most, v_max_s32(a, b));
      v_store(plane + x, v_low16(v_sar32(v_add32(a, half), shift),
                                 v_sar32(v_add32(b, half), shift)));
    }
    plane += wv_filter_stride(cols);
    samples += cols;
  }
  range[0] = v_least_s32(least);
  range[1] = v_most_s32(most);
}

// activities

// Two more columns at each side, because five of them add up
KERNEL void X(gradients)(const wv_filter_sums *sums,
                         const wv_filter_plane *plane, ptrdiff_t at,
                         ptrdiff_t stride, int cols) {
  const ptrdiff_t steps[2] = {1, stride};
  for (int i = 0; i < 2; ++i) {
    uint16_t *sum = sums->sum[i], *ring = sums->ring[i];
    for (int x = -2; x < cols + 2; x += 16) {
      const V change = v_abs16(X(second)(plane, at + x, steps[i]));
      const V gradient =
          v_min_s16(v_avg_u16(change, v_zero()), v_set16(WV_GRADIENT_MAX));
      const V more = v_sub16(gradient, v_load(ring + x));
      v_store(ring + x, gradient);
      v_store(sum + x, v_add16(v_load(sum + x), more));
    }
  }
}

HELPER V X(five)(const uint16_t *p) {
  const V left = v_add16(v_load(p - 2), v_load(p - 1));
  const V right = v_add16(v_load(p + 1), v_load(p + 2));
  return v_add16(v_add16(left, right), v_load(p));
}

// There is no comparison without sign, so the sums and the limits lose 32768.
KERNEL void X(activities)(const wv_filter_sums *sums, int cols,
                          const wv_filter_params *filter) {
  const V flip = v_set16(INT16_MIN);
  V limit[7];
  for (int i = 0; i < 7; ++i)
    limit[i] = v_set16(wv_min(filter->limits[i], 65535) - 32768);
  for (int x = 0; x < cols; x += 16) {
    const V sum =
        v_add16(X(five)(sums->sum[0] + x), X(five)(sums->sum[1] + x));
    const V flipped = v_xor(sum, flip);
    V activity = v_set16(7);
    for (int i = 0; i < 7; ++i) // a mask is -1
      activity = v_add16(activity, v_gt16(limit[i], flipped));
    h_store(sums->activity + x, h_pack_u16(activity));
  }
}

// The taps of 16 samples, each of them by its activity. X(find_taps) returns 0
// when none of these samples has any, and X(tap) gives tap i of all of them.

#if HAS_ALL
// Every tap is looked up in its row by the activities.
typedef struct {
  const int8_t (*tap)[16];
  H activity;
} X(taps);

HELPER int X(find_taps)(X(taps) * taps, const wv_filter_params *filter,
                        const uint8_t *activity) {
  taps->tap = (const int8_t(*)[16])filter->tap;
  taps->activity = h_load(activity);
  return h_any(h_look(h_load(filter->used), taps->activity));
}

HELPER V X(tap)(const X(taps) * taps, int i) {
  return v_wide_s8(h_look(h_load(taps->tap[i]), taps->activity));
}
#else
// The rows of taps of the 16 activities, turned so that every tap has a row
typedef struct {
  H tap[WV_FILTER_TAP_ROW];
} X(taps);

// Turns eight taps, from the first one on, by zipping the rows three times
// after the pairs are made
HELPER void X(turn)(H to[8], const int8_t (*row)[WV_FILTER_TAP_ROW],
                    const uint8_t *activity, int first) {
  H a[8], b[8];
  for (int i = 0; i < 8; ++i)
    a[i] = h_zip_lo8(h_load8(row[activity[i]] + first),
                     h_load8(row[activity[i + 8]] + first));
#define ZIP(to, from)                                                          \
  for (int i = 0; i < 4; ++i) {                                                \
    to[2 * i] = h_zip_lo8(from[i], from[i + 4]);                               \
    to[2 * i + 1] = h_zip_hi8(from[i], from[i + 4]);                           \
  }
  ZIP(b, a)
  ZIP(a, b)
  ZIP(to, a)
#undef ZIP
}

HELPER int X(find_taps)(X(taps) * taps, const wv_filter_params *filter,
                        const uint8_t *activity) {
  int any = 0;
  for (int i = 0; i < 16; ++i)
    any |= filter->used[activity[i]];
  for (int i = 0; any && i < filter->tapCount; i += 8)
    X(turn)(taps->tap + i, filter->tapRow, activity, i);
  return any;
}

HELPER V X(tap)(const X(taps) * taps, int i) { return v_wide_s8(taps->tap[i]); }
#endif

// The 12 pairs, two at a time. The clipped differences of three pairs go in one
// sum of 16 bits, and the four sums at the end in those of 32.
HELPER void X(add_pairs)(V sum[2], const wv_filter_rows *rows, int x,
                         const X(taps) * taps, V tau, int wide) {
  const V one = v_set16(1);
  const V middle = wide ? v_zero() : v_load(rows->low[WV_FILTER_REACH] + x);
  V near0 = v_zero(), near1 = near0, near2 = near0, near3 = near0;
#define PAIR(i, near)                                                          \
  X(pair)(&near, rows, x, i, middle, tau, X(tap)(taps, WV_FILTER_PAIRS + (i)), \
          wide)
#define TWO(i, nearA, nearB)                                                   \
  {                                                                            \
    const V a = PAIR(i, nearA), b = PAIR((i) + 1, nearB);                      \
    X(add_two)(sum, a, X(tap)(taps, i), b, X(tap)(taps, (i) + 1));             \
  }
  TWO(0, near0, near0)
  TWO(2, near0, near1)
  TWO(4, near1, near1)
  TWO(6, near2, near2)
  TWO(8, near2, near3)
  TWO(10, near3, near3)
#undef TWO
#undef PAIR
  X(add_two)(sum, near0, one, near1, one);
  X(add_two)(sum, near2, one, near3, one);
}

// Filters the 16 samples from column x on
HELPER void X(apply16)(int32_t *samples, const wv_filter_plane *planes,
                       ptrdiff_t at, ptrdiff_t stride,
                       const wv_filter_rows *rows, int x, const X(taps) * taps,
                       const wv_filter_params *filter, int wide) {
  V sum[2];
  sum[0] = sum[1] = v_set32(128 >> filter->shift);
  X(add_pairs)(sum, rows, x, taps, v_set16(filter->tau), wide);
  for (int i = 2 * WV_FILTER_PAIRS; i < filter->tapCount; i += 2) {
    const int two = i + 1 < filter->tapCount;
    const V a = X(cross)(planes + 1, filter->feature[i], at + x, stride);
    const V b =
        two ? X(cross)(planes + 1, filter->feature[i + 1], at + x, stride) : a;
    const V tapB = two ? X(tap)(taps, i + 1) : v_zero();
    X(add_two)(sum, a, X(tap)(taps, i), b, tapB);
  }
  v_undo(sum);
  for (int i = 0; i < 2; ++i) {
    int32_t *p = samples + x + 8 * i;
    v_store(p, v_add32(v_load(p), v_sar32(sum[i], 8 - filter->shift)));
  }
}

KERNEL void X(apply)(int32_t *samples, const wv_filter_plane *planes,
                     ptrdiff_t at, ptrdiff_t stride, int cols,
                     const uint8_t *activity, const wv_filter_params *filter) {
  const wv_filter_rows rows = wv_filter_rows_at(planes, at, stride);
  for (int x = 0; x < cols; x += 16) {
    X(taps) taps;
    if (!X(find_taps)(&taps, filter, activity + x))
      continue;
    if (planes->kind == WV_WIDE)
      X(apply16)(samples, planes, at, stride, &rows, x, &taps, filter, 1);
    else
      X(apply16)(samples, planes, at, stride, &rows, x, &taps, filter, 0);
  }
}

static const wv_filter_kernels X(path) = {X(round), X(gradients), X(activities),
                                          X(apply)};
