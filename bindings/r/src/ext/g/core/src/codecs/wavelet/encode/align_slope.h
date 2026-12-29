// What a position of the bands costs, and how the cost changes when they move.
// Part of align.c.
//
// Bands that are lined up look more alike, so their covariance has a smaller
// determinant, and that is what counts. A cell with the covariance C between
// its N bands takes about
//
//   8 log2(det(C + noise I) / noise^N)   bits,
//
// half a bit for each of its 16 coefficients and each power of two. It is the
// log cost of log_cost.h with the best matrix for that cell alone.
//
// The search needs the derivatives of that. While a band moves by less than
// half a pixel its cells change almost by a line, u + s v. u has the
// coefficients of the band and v those of its slope, which is how the plane
// changes when it moves by 1/64 pixel. There is a slope for every movement t,
// which is a band i(t) and an axis. With
//
//   M = the inverse of C + noise I,   P[b][t] = u_b . v_t,   Q = M P
//
// the derivatives of log(det(C + noise I)) are
//
//   first    2 Q[i(t)][t]
//   second   2 (M[i(t)][i(w)] (v_t . v_w - the sum over b of P[b][w] Q[b][t])
//               - Q[i(t)][w] Q[i(w)][t]).
//
// The functions here go over a batch of LANES cells at a time, and every number
// above is a row of LANES floats.

#define TRIANGLE(n) ((n) * ((n) + 1) / 2) // entries of a symmetric matrix

// Batches whose sums stay in floats, before they go to a double
#define SUMMED 64

// Adds log2 of numbers from 1 up, right to 2e-6. It takes the exponent from the
// bits of the number and a polynomial for the rest.
WV_INLINE void add_log2(float *restrict sum, const float *restrict v) {
  for (int l = 0; l < LANES; ++l) {
    int32_t bits;
    float m;
    memcpy(&bits, v + l, sizeof(bits));
    const int32_t one = (bits & 0x7fffff) | 0x3f800000;
    memcpy(&m, &one, sizeof(m));
    m -= 1;
    sum[l] += (float)((bits >> 23) - 127) +
              m * (1.442553163F +
                   m * (-.7182819843F +
                        m * (.458271116F +
                             m * (-.2795388997F +
                                  m * (.1234523132F + m * -.0264577679F)))));
  }
}

// The products of the cells of x with those of n others, four at a time because
// that takes fewer loads
WV_INLINE void find_products(float *restrict out, const float *restrict x,
                             const float *const *y, int n) {
  for (; n >= 4; n -= 4, y += 4, out += 4 * LANES) {
    const float *restrict a = y[0], *restrict b = y[1];
    const float *restrict c = y[2], *restrict d = y[3];
    for (int l = 0; l < LANES; ++l) {
      float p = 0, q = 0, r = 0, s = 0;
      for (int k = 0; k < CELL_COEFS; ++k) {
        const float v = x[k * LANES + l];
        p += v * a[k * LANES + l];
        q += v * b[k * LANES + l];
        r += v * c[k * LANES + l];
        s += v * d[k * LANES + l];
      }
      out[l] = p;
      out[LANES + l] = q;
      out[2 * LANES + l] = r;
      out[3 * LANES + l] = s;
    }
  }
  for (; n > 0; --n, ++y, out += LANES)
    for (int l = 0; l < LANES; ++l) {
      float p = 0;
      for (int k = 0; k < CELL_COEFS; ++k)
        p += x[k * LANES + l] * y[0][k * LANES + l];
      out[l] = p;
    }
}

// The covariances of the bands u, the lower triangle row after row
WV_INLINE void find_covariance(float *restrict c, const float *const *u,
                               int bands) {
  for (int b = 0; b < bands; ++b)
    find_products(c + TRIANGLE(b) * LANES, u[b], u, b + 1);
}

// Replaces the covariance c, plus the noise, by its Cholesky factor. The
// diagonal gets the inverse of the pivots. bits gets the sum of the logarithms
// of the squared pivots over the noise, which is that of the determinant.
WV_INLINE void factor(float *restrict c, float *restrict bits, int bands,
                      float noise) {
  for (int i = 0; i < bands; ++i) {
    float *ci = c + TRIANGLE(i) * LANES;
    for (int j = 0; j <= i; ++j) {
      const float *cj = c + TRIANGLE(j) * LANES;
      float s[LANES];
      memcpy(s, ci + j * LANES, sizeof(s));
      for (int k = 0; k < j; ++k)
        for (int l = 0; l < LANES; ++l)
          s[l] -= ci[k * LANES + l] * cj[k * LANES + l];
      if (j < i) {
        for (int l = 0; l < LANES; ++l)
          ci[j * LANES + l] = s[l] * cj[j * LANES + l];
        continue;
      }
      for (int l = 0; l < LANES; ++l) {
        const float p = s[l] / noise + 1;
        s[l] = p > 1 ? p : 1;
        ci[i * LANES + l] = 1 / sqrtf(noise * s[l]);
      }
      add_log2(bits, s);
    }
  }
}

// The bits of all the cells. Leaves those of every one in cellBits when that is
// not NULL.
static double price_cells(float *restrict cellBits, float *const *cells,
                          int bands, int batches, float noise) {
  float c[TRIANGLE(MOST_BANDS) * LANES];
  const float *u[MOST_BANDS];
  double all = 0;
  for (int from = 0; from < batches; from += SUMMED) {
    float sum[LANES] = {0};
    for (int i = from; i < wv_min(from + SUMMED, batches); ++i) {
      float bits[LANES] = {0};
      for (int b = 0; b < bands; ++b)
        u[b] = cells[b] + (ptrdiff_t)i * BATCH;
      find_covariance(c, u, bands);
      factor(c, bits, bands, noise);
      for (int l = 0; l < LANES; ++l)
        sum[l] += bits[l];
      for (int l = 0; l < LANES && cellBits != NULL; ++l)
        cellBits[(ptrdiff_t)i * LANES + l] = CELL_COEFS / 2 * bits[l];
    }
    for (int l = 0; l < LANES; ++l)
      all += (double)sum[l];
  }
  return CELL_COEFS / 2 * all;
}

// The whole inverse of the covariance from its factor
WV_INLINE void invert(float *restrict m, const float *restrict c, int bands) {
  float t[TRIANGLE(MOST_BANDS) * LANES]; // the inverse of the factor
  for (int i = 0; i < bands; ++i) {
    const float *ci = c + TRIANGLE(i) * LANES;
    float *ti = t + TRIANGLE(i) * LANES;
    for (int j = 0; j < i; ++j) {
      float s[LANES] = {0};
      for (int k = j; k < i; ++k)
        for (int l = 0; l < LANES; ++l)
          s[l] -= ci[k * LANES + l] * t[(TRIANGLE(k) + j) * LANES + l];
      for (int l = 0; l < LANES; ++l)
        ti[j * LANES + l] = s[l] * ci[i * LANES + l];
    }
    memcpy(ti + i * LANES, ci + i * LANES, LANES * sizeof(*ti));
  }
  for (int i = 0; i < bands; ++i)
    for (int j = 0; j <= i; ++j) {
      float s[LANES] = {0};
      for (int k = i; k < bands; ++k)
        for (int l = 0; l < LANES; ++l)
          s[l] += t[(TRIANGLE(k) + i) * LANES + l] *
                  t[(TRIANGLE(k) + j) * LANES + l];
      memcpy(m + (i * bands + j) * LANES, s, sizeof(s));
      memcpy(m + (j * bands + i) * LANES, s, sizeof(s));
    }
}

// Adds the derivatives of a batch, both without the factor 2 of the formulas
// above. u has the cells of the bands. v has those of the slopes, down the rows
// and along them for every band from first on, the ones that move. second is a
// lower triangle. room has bands (bands + 2 moves) rows of LANES.
WV_INLINE void add_derivatives(float *restrict gradient, float *restrict second,
                               const float *const *u, const float *const *v,
                               int bands, int first, float noise,
                               float *restrict room) {
  const int moves = 2 * (bands - first);
  float c[TRIANGLE(MOST_BANDS) * LANES], s[2 * MOST_BANDS * LANES];
  float bits[LANES] = {0};
  float *m = room, *p = m + bands * bands * LANES;
  float *q = p + bands * moves * LANES;
  find_covariance(c, u, bands);
  factor(c, bits, bands, noise);
  invert(m, c, bands);
  for (int b = 0; b < bands; ++b)
    find_products(p + b * moves * LANES, u[b], v, moves);
  for (int b = 0; b < bands; ++b)
    for (int t = 0; t < moves; ++t) {
      float *o = q + (b * moves + t) * LANES;
      memset(o, 0, LANES * sizeof(*o));
      for (int k = 0; k < bands; ++k)
        for (int l = 0; l < LANES; ++l)
          o[l] +=
              m[(b * bands + k) * LANES + l] * p[(k * moves + t) * LANES + l];
    }
  for (int t = 0; t < moves; ++t) {
    const int i = first + t / 2;
    for (int l = 0; l < LANES; ++l)
      gradient[t * LANES + l] += q[(i * moves + t) * LANES + l];
    find_products(s, v[t], v, t + 1);
    for (int w = 0; w <= t; ++w, second += LANES) {
      const int j = first + w / 2;
      float *z = s + w * LANES;
      for (int k = 0; k < bands; ++k)
        for (int l = 0; l < LANES; ++l)
          z[l] -=
              p[(k * moves + w) * LANES + l] * q[(k * moves + t) * LANES + l];
      for (int l = 0; l < LANES; ++l)
        second[l] +=
            m[(i * bands + j) * LANES + l] * z[l] -
            q[(i * moves + w) * LANES + l] * q[(j * moves + t) * LANES + l];
    }
  }
}

// The derivatives summed over count batches, those in list. second has moves x
// moves numbers. height is that of every cell over FLAT, and it scales the
// slopes, because a cell moves by the shift of its band times its height.
static void sum_derivatives(double *gradient, double *second,
                            float *const *cells, float *const *slope,
                            const float *height, const int32_t *list, int count,
                            int bands, int first, float noise,
                            float *restrict room) {
  const int moves = 2 * (bands - first);
  float *scaled = room, *g = scaled + moves * BATCH, *h = g + moves * LANES;
  float *more = h + TRIANGLE(moves) * LANES;
  const float *u[MOST_BANDS], *v[2 * MOST_BANDS];
  memset(gradient, 0, (size_t)moves * sizeof(*gradient));
  memset(second, 0, (size_t)(moves * moves) * sizeof(*second));
  for (int t = 0; t < moves; ++t)
    v[t] = scaled + t * BATCH;
  for (int from = 0; from < count; from += SUMMED) {
    memset(g, 0, (size_t)(moves + TRIANGLE(moves)) * LANES * sizeof(*g));
    for (int i = from; i < wv_min(from + SUMMED, count); ++i) {
      const float *by = height + (ptrdiff_t)list[i] * LANES;
      for (int b = 0; b < bands; ++b)
        u[b] = cells[b] + (ptrdiff_t)list[i] * BATCH;
      for (int t = 0; t < moves; ++t) {
        const float *restrict x = slope[t] + (ptrdiff_t)i * BATCH;
        for (int k = 0; k < CELL_COEFS; ++k)
          for (int l = 0; l < LANES; ++l)
            scaled[t * BATCH + k * LANES + l] = by[l] * x[k * LANES + l];
      }
      add_derivatives(g, h, u, v, bands, first, noise, more);
    }
    const float *at = h;
    for (int t = 0; t < moves; ++t) {
      for (int l = 0; l < LANES; ++l)
        gradient[t] += (double)g[t * LANES + l];
      for (int w = 0; w <= t; ++w, at += LANES)
        for (int l = 0; l < LANES; ++l)
          second[t * moves + w] += (double)at[l];
    }
  }
  for (int t = 0; t < moves; ++t)
    for (int w = 0; w < t; ++w)
      second[w * moves + t] = second[t * moves + w];
}

// Floats of the room of sum_derivatives
static size_t derivatives_room(int bands, int moves) {
  return (size_t)((moves + TRIANGLE(moves) + bands * (bands + 2 * moves)) *
                      LANES +
                  moves * BATCH);
}
