// The kernels of mix.c in vectors, part of that file. Each one does what the
// plain function with its name does.

// the bands

// lift_pixel() of eight pixels
HELPER V X(lift_pixels)(V v, int lift) {
  if (lift >= 0)
    return v_shl32(v, lift);
  return v_add32(v_sar32(v, -lift), v_and(v_shr32(v, -lift - 1), v_set32(1)));
}

// A sample is 2^16 high + low, with low from 0 to 65535, and both have 16 bits
// for the products. These take numbers with a sign, so low loses 32768. What
// that takes off is 2^15 times the sum of the weights, and after the shift by
// 14 it is 2 times the sum, which goes back with the mean. The matrix only
// turns, so the absolute weights of a band add up to less than 2^16 and the
// sums of those products fit in 32 bits.
HELPER void X(mix_any)(int32_t *out, size_t outStride, const int32_t *in,
                       size_t stride, const int32_t *prediction,
                       const band_matrix *matrix, size_t n,
                       const int components, const int bands) {
  const V flip = v_set16(-32768);
  V weight[WV_MAX_BANDS][WV_MAX_BANDS / 2], mean[WV_MAX_BANDS];
  for (int b = 0; b < bands; ++b) {
    const int32_t *w = matrix->weight[b];
    uint32_t sum = 0;
    for (int c = 0; c < components; ++c)
      sum += (uint32_t)w[c];
    for (int c = 0; c < components; c += 2)
      weight[b][c / 2] = v_duo_set(w[c], c + 1 < components ? w[c + 1] : 0);
    mean[b] = v_set32((int32_t)((uint32_t)matrix->mean[b] + 2u * sum));
  }
  for (size_t i = 0; i < n; i += 8) {
    V low[WV_MAX_BANDS / 2], high[WV_MAX_BANDS / 2];
    for (int c = 0; c < components; c += 2) {
      const int32_t *p = in + (size_t)c * stride + i;
      const V a = v_load(p);
      const V b = c + 1 < components ? v_load(p + stride) : v_zero();
      low[c / 2] = v_xor(v_duo32(a, b, 0), flip);
      high[c / 2] = v_duo32(a, b, 16);
    }
    for (int b = 0; b < bands; ++b) {
      V lowSum = v_set32(8192), v = v_zero();
      for (int c = 0; c < components; c += 2) {
        lowSum = v_madd(lowSum, low[c / 2], weight[b][c / 2]);
        v = v_madd(v, high[c / 2], weight[b][c / 2]);
      }
      v = v_add32(v_add32(v_shl32(v, 2), v_sar32(lowSum, 14)), mean[b]);
      if (prediction != NULL)
        v = v_add32(v,
                    X(lift_pixels)(v_load(prediction + (size_t)b * stride + i),
                                   matrix->lift));
      v_store(out + (size_t)b * outStride + i, v);
    }
  }
}

// The numbers of bands that images have are constants here, so the compiler
// makes a loop for each of them.
KERNEL void X(mix)(int32_t *out, size_t outStride, const int32_t *in,
                   size_t stride, const int32_t *prediction,
                   const band_matrix *matrix, size_t n) {
  const int components = matrix->components, bands = matrix->bands;
  if (components == 4 && bands == 4)
    X(mix_any)(out, outStride, in, stride, prediction, matrix, n, 4, 4);
  else if (components == 6 && bands == 6)
    X(mix_any)(out, outStride, in, stride, prediction, matrix, n, 6, 6);
  else if (components == 7 && bands == 7)
    X(mix_any)(out, outStride, in, stride, prediction, matrix, n, 7, 7);
  else
    X(mix_any)(out, outStride, in, stride, prediction, matrix, n, components,
               bands);
}

// the pixels

// Eight samples to pixels, still in 32 bits. What is over the largest pixel is
// cut before the rounding, which then cannot wrap.
HELPER V X(round_pixels)(V v, const pixel_range *range) {
  if (range->down > 0) {
    const int half = 1 << (range->down - 1);
    v = v_min_s32(v, v_set32(INT32_MAX - half));
    return v_sar32(v_add32(v, v_set32(half)), range->down);
  }
  v = v_min_s32(v_max_s32(v, v_zero()), v_set32(65535));
  return v_shl32(v, -range->down);
}

HELPER V X(pixels16)(const int32_t *in, const pixel_range *range) {
  const V v = v_pack_u32(X(round_pixels)(v_load(in), range),
                         X(round_pixels)(v_load(in + 8), range));
  return v_min_u16(v_max_u16(v, v_set16(range->least)), v_set16(range->most));
}

KERNEL void X(pixels)(uint16_t *out, const int32_t *in,
                      const pixel_range *range, size_t n) {
  for (size_t i = 0; i < n; i += 16)
    v_store(out + i, X(pixels16)(in + i, range));
}

// the passes

KERNEL void X(weigh)(int16_t *weights, const uint16_t *heights, int shift,
                     int n) {
  for (int i = 0; i < n; i += 16) {
    const V half = v_mulr16(v_load(heights + i), v_set16(shift));
    const V w = v_add16(half, half), square = v_mulr16(w, w);
    const V third = v_mulr16(square, w), fourth = v_mulr16(square, square);
    v_store(weights + i, v_add16(v_sub16(v_sub16(square, w), third), fourth));
  }
}

// The new value of eight samples
HELPER V X(pass8)(V x, V before, V after, const int16_t *weights) {
  return v_add32(x, v_mulr15(v_sub32(before, after), h_load(weights)));
}

HELPER void X(step)(int32_t *x, const int32_t *before, const int32_t *after,
                    const int16_t *weights) {
  for (int i = 0; i < SLICE; i += 8)
    v_store(x + i, X(pass8)(v_load(x + i), v_load(before + i),
                            v_load(after + i), weights + i));
}

PASSES(ISA, X(ISA_TARGET), X(step))

// Every column needs the one that was just done. With one pass it is still in a
// register, so nothing has to come back from memory.
KERNEL void X(pass_one)(const pass_chain *chain, int from, int to) {
  enum { BLOCKS = SLICE / 8 };
  V x[BLOCKS], after[BLOCKS];
  int32_t *column = find_column(chain, from);
  for (int i = 0; i < BLOCKS; ++i) {
    x[i] = v_load(column + 8 * i);
    after[i] = v_load(find_column(chain, from + 1) + 8 * i);
  }
  for (int p = from; p >= to; --p) {
    int32_t *next = find_column(chain, p - 1);
    const int16_t *weights = find_weights(chain, p);
    for (int i = 0; i < BLOCKS; ++i) {
      const V before = v_load(next + 8 * i);
      after[i] = X(pass8)(x[i], before, after[i], weights + 8 * i);
      v_store(column + 8 * i, after[i]);
      x[i] = before;
    }
    column = next;
  }
}

// rows to columns

// Turns two squares of 4 x 4 numbers, one in each half of the blocks. Rows i
// and i + 4 of the result are for the same rows of the image.
HELPER void X(turn_halves)(V a[8]) {
  V b[8];
  for (int i = 0; i < 8; i += 2) {
    b[i] = v_zip_lo32(a[i], a[i + 1]);
    b[i + 1] = v_zip_hi32(a[i], a[i + 1]);
  }
  for (int i = 0; i < 8; i += 4) {
    a[i] = v_zip_lo64(b[i], b[i + 2]);
    a[i + 1] = v_zip_hi64(b[i], b[i + 2]);
    a[i + 2] = v_zip_lo64(b[i + 1], b[i + 3]);
    a[i + 3] = v_zip_hi64(b[i + 1], b[i + 3]);
  }
}

KERNEL void X(turn)(int32_t *out, size_t outStride, const int32_t *in,
                    size_t stride, int rows, int cols) {
  for (int y = 0; y < rows; y += 8)
    for (int x = 0; x < cols; x += 8) {
      V a[8];
      for (int i = 0; i < 8; ++i)
        a[i] = v_load(in + (size_t)(y + i) * stride + (size_t)x);
      X(turn_halves)(a);
      for (int i = 0; i < 4; ++i) {
        int32_t *to = out + (size_t)(x + i) * outStride + (size_t)y;
        v_store(to, v_lows(a[i], a[i + 4]));
        v_store(to + 4 * outStride, v_highs(a[i], a[i + 4]));
      }
    }
}

// Eight columns of 16 samples to pixels by rows. Block i has row i in its first
// half and row i + 8 in its second one.
HELPER void X(turn8)(V out[8], const int32_t *in, const pixel_range *range) {
  V a[8];
  for (int i = 0; i < 8; ++i)
    a[i] = X(pixels16)(in + i * SLICE, range);
  for (int i = 0; i < 4; ++i) {
    out[i] = v_zip_lo16(a[2 * i], a[2 * i + 1]);
    out[i + 4] = v_zip_hi16(a[2 * i], a[2 * i + 1]);
  }
  X(turn_halves)(out);
}

KERNEL void X(turn_pixels)(uint16_t *out, size_t stride, const int32_t *in,
                           const pixel_range *range) {
  for (int y = 0; y < SLICE; y += 16, out += 16 * stride) {
    V left[8], right[8];
    X(turn8)(left, in + y, range);
    X(turn8)(right, in + 8 * SLICE + y, range);
    for (size_t i = 0; i < 8; ++i) {
      v_store(out + i * stride, v_lows(left[i], right[i]));
      v_store(out + (i + 8) * stride, v_highs(left[i], right[i]));
    }
  }
}

static const kernels X(path) = {X(mix),      X(pixels),     X(weigh),
                                X(pass_row), X(pass_one),   X(pass_all),
                                X(turn),     X(turn_pixels)};
