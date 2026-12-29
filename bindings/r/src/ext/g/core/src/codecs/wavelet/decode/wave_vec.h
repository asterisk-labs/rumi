// The kernels of wave.c in vectors, part of that file. They make the sum and
// the difference of two samples, eight columns at a time, and from these the
// samples.

#define LOAD(p) v_hold(v_load(p))

KERNEL void X(range)(int32_t range[2], const int32_t *v, int n) {
  V least = v_load(v), most = least;
  for (int i = 8; i < n; i += 8) {
    const V a = LOAD(v + i);
    least = v_min_s32(least, a);
    most = v_max_s32(most, a);
  }
  range[0] = v_least_s32(least);
  range[1] = v_most_s32(most);
}

// The taps in blocks. They are copies, so the compiler knows that the rows it
// writes do not change them.
typedef struct {
  V sum[PAIRS], difference[PAIRS];
  V minus[HIGHS]; // all ones for a high input that changes sign
} X(taps);

HELPER X(taps) X(spread_taps)(const taps *t, const inputs *in, int sums) {
  const int32_t *sum = sums == NARROW ? t->narrowSum : t->sum;
  X(taps) all;
  for (int i = 0; i < PAIRS; ++i) {
    all.sum[i] = v_set32(sum[i]);
    all.difference[i] = v_set32(t->difference[i]);
  }
  for (int i = 0; i < HIGHS; ++i)
    all.minus[i] = v_set32(in->sign[i] < 0 ? -1 : 0);
  return all;
}

// sum += v tap. Wide, the sum has 64 bits and takes two blocks.
HELPER void X(add_tap)(V sum[2], V v, V tap, int wide) {
#if HAS_ALL
  if (wide) {
    v_madd64(sum, v, tap);
    return;
  }
#endif
  (void)wide;
  sum[0] = v_add32(sum[0], v_mul32(v, tap));
}

// The input i away from the middle one, for the columns from x on. Along a row
// all of them come from two pointers.
HELPER V X(low_input)(const inputs *in, int i, int x, int across) {
  return LOAD((across ? in->low[REACH] + i : in->low[REACH + i]) + x);
}
HELPER V X(high_input)(const inputs *in, const X(taps) * t, int i, int x,
                       int across, int mirrored) {
  const V v = LOAD(
      (across ? in->high[HIGH_REACH] + i : in->high[HIGH_REACH + i]) + x);
  const V minus = t->minus[HIGH_REACH + i];
  return mirrored ? v_sub32(v_xor(v, minus), minus) : v;
}

// The even and the odd samples of eight columns. Every caller gives constants
// from across on. Narrow, the rounding is in sum from the start, and the middle
// low input, which narrowSum leaves out, goes on top at the end.
HELPER void X(join)(V *even, V *odd, const inputs *in, int x,
                    const X(taps) * t, int across, int hasHigh, int mirrored,
                    int wide) {
  const V middle = X(low_input)(in, 0, x, across);
  V sum[2] = {v_set32(wide ? 0 : ONE), v_zero()};
  V difference[2] = {v_zero(), v_zero()};
  X(add_tap)(sum, middle, t->sum[0], wide);
#define LOW_PAIR(i)                                                            \
  {                                                                            \
    const V a = X(low_input)(in, i, x, across);                                \
    const V b = X(low_input)(in, -(i), x, across);                             \
    X(add_tap)(sum, v_add32(a, b), t->sum[i], wide);                           \
    X(add_tap)(difference, v_sub32(a, b), t->difference[i], wide);             \
  }
#define HIGH_PAIR(i)                                                           \
  {                                                                            \
    const V a = X(high_input)(in, t, i, x, across, mirrored);                  \
    const V b = X(high_input)(in, t, -(i), x, across, mirrored);               \
    X(add_tap)(sum, v_sub32(a, b), t->sum[REACH + (i)], wide);                 \
    X(add_tap)(difference, v_add32(a, b), t->difference[REACH + (i)], wide);   \
  }
  LOW_PAIR(1)
  LOW_PAIR(2)
  LOW_PAIR(3)
  LOW_PAIR(4)
  if (hasHigh) {
    X(add_tap)(difference, X(high_input)(in, t, 0, x, across, mirrored),
               t->difference[0], wide);
    HIGH_PAIR(1)
    HIGH_PAIR(2)
  }
#undef LOW_PAIR
#undef HIGH_PAIR
  // both are twice a sample, so one bit more goes
#if HAS_ALL
  if (wide) {
    const V up[2] = {v_add64(sum[0], difference[0]),
                     v_add64(sum[1], difference[1])};
    const V down[2] = {v_sub64(sum[0], difference[0]),
                       v_sub64(sum[1], difference[1])};
    *even = v_round64(up, TAP_BITS + 1);
    *odd = v_round64(down, TAP_BITS + 1);
    return;
  }
#endif
  *even = v_add32(
      middle, v_sar32(v_add32(sum[0], difference[0]), TAP_BITS + 1));
  *odd = v_add32(
      middle, v_sar32(v_sub32(sum[0], difference[0]), TAP_BITS + 1));
}

// Runs X(join) and then STORE over the columns of a row
#define EACH(across, hasHigh, mirrored, wide)                                  \
  for (int x = 0; x < cols; x += 8) {                                          \
    V even8, odd8;                                                             \
    X(join)(&even8, &odd8, in, x, &t, across, hasHigh, mirrored, wide);        \
    STORE                                                                      \
  }

KERNEL void X(down)(int32_t *even, int32_t *odd, const inputs *rows, int cols,
                    const taps *all, int sums) {
  const inputs copy = *rows, *in = &copy;
  const X(taps) t = X(spread_taps)(all, rows, sums);
#define STORE                                                                  \
  v_store(even + x, even8);                                                    \
  v_store(odd + x, odd8);
  if (sums == ANY || (sums == WIDE && !HAS_ALL)) {
    down_plain(even, odd, rows, cols, all, sums);
  } else if (sums == WIDE) {
    EACH(0, 1, 1, 1)
  } else if (!in->hasHigh) {
    EACH(0, 0, 0, 0)
  } else if (in->mirrored) {
    EACH(0, 1, 1, 0)
  } else {
    EACH(0, 1, 0, 0)
  }
#undef STORE
}

KERNEL void X(across)(int32_t *dst, const inputs *rows, int cols,
                      const taps *all, int sums) {
  const inputs copy = *rows, *in = &copy;
  const X(taps) t = X(spread_taps)(all, rows, sums);
#define STORE                                                                  \
  const V a = v_zip_lo32(even8, odd8), b = v_zip_hi32(even8, odd8);            \
  v_store(dst + 2 * x, v_lows(a, b));                                          \
  v_store(dst + 2 * x + 8, v_highs(a, b));
  if (sums == ANY || (sums == WIDE && !HAS_ALL)) {
    across_plain(dst, rows, cols, all, sums);
  } else if (sums == WIDE) {
    EACH(1, 1, 0, 1)
  } else if (in->hasHigh) {
    EACH(1, 1, 0, 0)
  } else {
    EACH(1, 0, 0, 0)
  }
#undef STORE
}

static const kernels X(path) = {X(down), X(across), X(range), 8};

#undef EACH
#undef LOAD
