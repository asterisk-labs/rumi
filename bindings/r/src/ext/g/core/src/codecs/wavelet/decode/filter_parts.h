// What a filter multiplies with its taps, in vectors of 16 samples. filter.c
// needs it to run a filter and encode/filter.c to choose one, so both of their
// filter_vec.h include it. All of it is held in 16 bits.
//
// An index, at, counts from the first sample of a plane.

// p less c, for samples of 32 bits
HELPER V X(apart)(const int32_t *p, const int32_t *c) {
  return v_pack_s32(v_sub32(v_load(p), v_load(c)),
                    v_sub32(v_load(p + 8), v_load(c + 8)));
}

// wv_second_difference() of eight samples of 32 bits
HELPER V X(second8)(const int32_t *p, ptrdiff_t step) {
  const V c = v_load(p);
  return v_sub32(v_add32(v_load(p + step), v_load(p - step)), v_add32(c, c));
}

// The same of 16 samples of any plane
HELPER V X(second)(const wv_filter_plane *plane, ptrdiff_t at, ptrdiff_t step) {
  if (plane->kind == WV_WIDE)
    return v_pack_s32(X(second8)(plane->all + at, step),
                      X(second8)(plane->all + at + 8, step));
  const int16_t *p = plane->low + at;
  const V c = v_load(p);
  return v_sat_add_s16(v_sub16(v_load(p + step), c),
                       v_sub16(v_load(p - step), c));
}

// sum += a wa + b wb, in 32 bits. The columns are in the order of v_duo16.
HELPER void X(add_two)(V sum[2], V a, V wa, V b, V wb) {
  V value[2], weight[2];
  v_duo16(value, a, b);
  v_duo16(weight, wa, wb);
  sum[0] = v_madd(sum[0], value[0], weight[0]);
  sum[1] = v_madd(sum[1], value[1], weight[1]);
}

// The second differences along both diagonals together. That adds four
// differences, which only WV_CALM lets add up in 16 bits.
HELPER V X(corners)(const wv_filter_plane *plane, ptrdiff_t at,
                    ptrdiff_t stride) {
  if (plane->kind == WV_WIDE) {
    const int32_t *p = plane->all + at;
    return v_pack_s32(
        v_add32(X(second8)(p, stride + 1), X(second8)(p, stride - 1)),
        v_add32(X(second8)(p + 8, stride + 1), X(second8)(p + 8, stride - 1)));
  }
  const int16_t *p = plane->low + at, *above = p - stride, *below = p + stride;
  const V c = v_load(p), one = v_set16(1);
  const V a = v_sub16(v_load(above - 1), c), b = v_sub16(v_load(above + 1), c);
  const V d = v_sub16(v_load(below - 1), c), e = v_sub16(v_load(below + 1), c);
  V sum[2] = {v_zero(), v_zero()};
  if (plane->kind == WV_CALM)
    return v_add16(v_add16(a, b), v_add16(d, e));
  X(add_two)(sum, a, one, b, one);
  X(add_two)(sum, d, one, e, one);
  return v_undo_pack(sum);
}

// Pair i of the samples from column x on. Returns the sum of both differences
// and adds the clipped one, times its tap, to clipped. tau is at most 33 and a
// tap 127, so clipped has room for three pairs. middle has the samples
// themselves when they have 16 bits.
HELPER V X(pair)(V *clipped, const wv_filter_rows *rows, int x, int i, V middle,
                 V tau, V tap, int wide) {
  const int dy = wv_pair_y[i], dx = wv_pair_x[i], mid = WV_FILTER_REACH;
  const V under = v_sub16(v_zero(), tau);
  V a, b;
  if (wide) {
    a = X(apart)(rows->all[mid + dy] + x + dx, rows->all[mid] + x);
    b = X(apart)(rows->all[mid - dy] + x - dx, rows->all[mid] + x);
  } else {
    a = v_sub16(v_load(rows->low[mid + dy] + x + dx), middle);
    b = v_sub16(v_load(rows->low[mid - dy] + x - dx), middle);
  }
  const V near = v_add16(v_max_s16(v_min_s16(a, tau), under),
                         v_max_s16(v_min_s16(b, tau), under));
  *clipped = v_add16(*clipped, v_mul16(near, tap));
  return v_sat_add_s16(a, b);
}

// A second difference of another component. planes begins with the first of
// them, and feature is as in wv_filter_params.
HELPER V X(cross)(const wv_filter_plane *planes, int feature, ptrdiff_t at,
                  ptrdiff_t stride) {
  const wv_filter_plane *plane = planes + feature / 3;
  return feature % 3 == 2 ? X(corners)(plane, at, stride)
                          : X(second)(plane, at, feature % 3 == 0 ? 1 : stride);
}
