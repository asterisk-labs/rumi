// The kernel of predict.c in vectors, part of that file.

// 16 values at a time, and the rows go in pairs. The products take numbers with
// a sign, so 32768 goes off every pixel, and that many times the weights comes
// back together with half.
KERNEL void X(sum)(int32_t *out, const uint16_t *const *row,
                   const int32_t *weight, int rows, int n, int32_t half,
                   int shift) {
  const V flip = v_set16(-32768);
  uint32_t start = (uint32_t)half;
  int x = 0;
  for (int j = 0; j < rows; ++j)
    start += 32768u * (uint32_t)weight[j];
  for (; x + 16 <= n; x += 16) {
    V sum[2] = {v_set32((int32_t)start), v_set32((int32_t)start)};
    for (int j = 0; j < rows; j += 2) {
      const V weights = v_duo_set(weight[j], weight[j + 1]);
      V pixels[2];
      v_duo16(pixels, v_xor(v_load(row[j] + x), flip),
              v_xor(v_load(row[j + 1] + x), flip));
      sum[0] = v_madd(sum[0], pixels[0], weights);
      sum[1] = v_madd(sum[1], pixels[1], weights);
    }
    v_undo(sum);
    v_store(out + x, v_sar32(sum[0], shift));
    v_store(out + x + 8, v_sar32(sum[1], shift));
  }
  for (; x < n; ++x) {
    int32_t v = half;
    for (int j = 0; j < rows; ++j)
      v += weight[j] * row[j][x];
    out[x] = v >> shift;
  }
}

static const kernels X(path) = {X(sum)};
