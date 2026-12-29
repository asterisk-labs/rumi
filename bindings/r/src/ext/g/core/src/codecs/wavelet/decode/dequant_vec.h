// The two kernels of dequant.c in vectors, part of that file.

#if HAS_ALL
HELPER V X(look_up)(const uint8_t table[32], V at) {
  return v_join(h_look32(table, v_low(at)), h_look32(table, v_high(at)));
}

// The offsets of 32 levels with the sign of the level. levels has them in 8
// bits.
HELPER V X(offsets)(V levels, const uint8_t *contexts, const level_step *step) {
  const V size = v_abs8(levels), over2 = v_gt8(size, v_set8(2));
  const V at = v_and(v_shr16(v_load(contexts), 2), v_set8(31));
  V offset = X(look_up)(step->offset[0], at);
  if (v_any(over2)) {
    const V over4 = v_gt8(size, v_set8(4));
    offset = v_select(offset, X(look_up)(step->offset[1], at), over2);
    offset = v_select(offset, X(look_up)(step->offset[2], at), over4);
  }
  return v_sign8(offset, levels);
}

// Takes 32 levels at a time. When one of them is too large for 16 bits all of
// them go to the plain function.
KERNEL uint32_t X(levels)(int32_t *levels, const uint8_t *contexts, size_t n,
                          const level_step *step) {
  V peak = v_zero();
  uint32_t rest = 0, top;
  size_t i = 0;
  const V half = v_set32(1 << (step->shift - 1));
  for (; i + 32 <= n; i += 32) {
    V v[4], product[4], all = v_zero();
    for (int j = 0; j < 4; ++j) {
      v[j] = v_load(levels + i + 8 * j);
      all = v_or(all, v_abs32(v[j]));
    }
    if (!v_any(all))
      continue;
    if (v_any(v_shr32(all, SHORT_LEVEL_BITS))) {
      top = levels_plain(levels + i, contexts + i, 32, step);
      rest = top > rest ? top : rest;
      continue;
    }
    const V a = v_pack_s32(v[0], v[1]), b = v_pack_s32(v[2], v[3]);
    // -128 has no opposite in 8 bits, and -127 has the same offset
    const V cut = v_max_s8(v_pack_s16(a, b), v_set8(-127));
    const V offset = X(offsets)(cut, contexts + i, step);
    v_mul_wide(product, v_add16(v_shl16(a, 6), v_wide_s8(v_low(offset))),
               (int)step->mul);
    v_mul_wide(product + 2, v_add16(v_shl16(b, 6), v_wide_s8(v_high(offset))),
               (int)step->mul);
    for (int j = 0; j < 4; ++j) {
      const V c = v_sar32(v_add32(product[j], half), step->shift);
      v_store(levels + i + 8 * j, c);
      peak = v_max_s32(peak, v_abs32(c));
    }
  }
  top = levels_plain(levels + i, contexts + i, n - i, step);
  rest = top > rest ? top : rest;
  top = (uint32_t)v_most_s32(peak);
  return top > rest ? top : rest;
}
#endif

// Eight columns at a time, from the first row of the slice to the last one. The
// components go in pairs, because v_madd adds two products.
//
// The matrices only turn, so the absolute entries that a component takes add up
// to less than 2^16 and those sums fit in 32 bits. A coefficient is under 2^24.
// Split, it is 2^14 high + low. The low parts are added, rounded and shifted,
// and the products of the high ones, which are whole after the shift, go on
// top.
HELPER void X(turn_any)(const slice *part, const class_matrices *matrices,
                        int components, int split,
                        uint32_t peak[WV_MAX_BANDS]) {
  const V lowBits = v_set16((1 << 14) - 1);
  const int pairs = (components + 1) / 2;
  V top[WV_MAX_BANDS];
  for (int c = 0; c < components; ++c)
    top[c] = v_zero();
  for (int x = 0; x < part->cols; x += 8) {
    const V_columns class =
        v_columns(part->classes + x / part->cellCols, part->cellCols);
    V entry[WV_MAX_BANDS / 2][WV_MAX_BANDS];
    for (int i = 0; i < pairs; ++i)
      for (int c = 0; c < components; ++c)
        entry[i][c] = v_duo_of(v_pick32(matrices->pairs[i][c], class));
    for (int y = 0; y < part->rows; ++y) {
      int32_t *p =
          part->coefficients + (size_t)y * (size_t)part->cols + (size_t)x;
      V high[WV_MAX_BANDS / 2], low[WV_MAX_BANDS / 2];
      for (int i = 0; i < pairs; ++i) {
        const int32_t *first = p + (size_t)(2 * i) * part->plane;
        const V a = v_load(first);
        const V b =
            2 * i + 1 < components ? v_load(first + part->plane) : v_zero();
        low[i] = v_duo32(a, b, 0);
        if (split) {
          high[i] = v_duo32(a, b, 14);
          low[i] = v_and(low[i], lowBits);
        }
      }
      for (int c = 0; c < components; ++c, p += part->plane) {
        V sum = v_set32(1 << 13);
        for (int i = 0; i < pairs; ++i)
          sum = v_madd(sum, low[i], entry[i][c]);
        sum = v_sar32(sum, 14);
        for (int i = 0; split && i < pairs; ++i)
          sum = v_madd(sum, high[i], entry[i][c]);
        v_store(p, sum);
        top[c] = v_max_u32(top[c], v_abs32(sum));
      }
    }
  }
  for (int c = 0; c < components; ++c)
    peak[c] = v_most_u32(top[c]);
}

// The numbers of components that images have are constants here, so the
// compiler makes a loop for each of them.
KERNEL void X(turn)(const slice *part, const class_matrices *matrices,
                    int split, uint32_t peak[WV_MAX_BANDS]) {
  if (split)
    X(turn_any)(part, matrices, part->components, 1, peak);
  else if (part->components == 3)
    X(turn_any)(part, matrices, 3, 0, peak);
  else if (part->components == 4)
    X(turn_any)(part, matrices, 4, 0, peak);
  else if (part->components == 6)
    X(turn_any)(part, matrices, 6, 0, peak);
  else if (part->components == 7)
    X(turn_any)(part, matrices, 7, 0, peak);
  else
    X(turn_any)(part, matrices, part->components, 0, peak);
}

#if HAS_ALL
static const kernels X(path) = {X(levels), X(turn)};
#else
static const kernels X(path) = {levels_plain, X(turn)};
#endif
