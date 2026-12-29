// The wavelets of the encoder, in floating point.
//
// One depth of a wavelet splits a plane in four subbands of half the rows and
// half the columns. It goes along the rows first and down the columns then, and
// each time a low filter keeps the mean of the neighbours and a high one their
// differences.
//
//   LL   low both ways, a smaller version of the plane
//   HL   high along the rows, where the vertical edges are
//   LH   high down the columns, where the horizontal ones are
//   HH   high both ways
//
// The next depth splits LL again. There are two wavelets.
//
// - The 10/18 one of the format. wve_wave gives the coefficients that are
//   coded. wve_wave_back does what the decoder does with them, but for the
//   roundings. wve_wave_adjoint takes an error of the pixels to the
//   coefficients, to know which of them could make it smaller.
// - The 9/7 one, with which mix.c and predict.c look at the bands.
//   align_cells.h has it too, for planes that come row by row.
//
// Past a border a plane goes on with its mirror. The 10/18 filters have an even
// length, so the mirror stands half a sample past the last one, which comes
// twice. That of the 9/7 stands on the last sample.

#include "encoder.h"
#include "wave_taps.h"

#include <stdlib.h>
#include <string.h>

#define PAD 16 // samples of the mirror at each side, more than any filter needs
#define TOGETHER 64 // columns that go down together, to stay in the cache

// Where the subbands of a depth start among all the coefficients. All that is
// coarser stands before, and it is as large as one of the three.
static size_t depth_start(int planes, int rows, int cols, int depth) {
  return (size_t)planes * (size_t)(rows >> (depth + 1)) *
         (size_t)(cols >> (depth + 1));
}

// 10/18, from samples to coefficients

// The first half of the taps of the two filters. The low one is symmetric, and
// the second half of the high one has the sign changed.
typedef struct {
  const float *low, *high;
  int lows, highs; // how many of each
} filter_bank;

static filter_bank analysis_bank(int pair) {
  const filter_bank b = {WVE_DOWN_LOW[pair], WVE_DOWN_HIGH[pair], 5, 9};
  return b;
}

static filter_bank adjoint_bank(int pair) {
  const filter_bank b = {WVE_UP_LOW[pair], WVE_UP_HIGH[pair], 9, 5};
  return b;
}

// Splits a row of 2 n samples in n low and n high ones. even and odd have room
// for n samples and the mirror at both sides.
static void split_row(float *restrict low, float *restrict high,
                      const float *restrict x, int n, const filter_bank *b,
                      float *restrict even, float *restrict odd) {
  even += PAD;
  odd += PAD;
  for (int i = 0; i < n; ++i) {
    even[i] = x[2 * i];
    odd[i] = x[2 * i + 1];
  }
  for (int i = 1; i <= 5; ++i) {
    even[-i] = x[wv_mirror(-2 * i, 2 * n)];
    odd[-i] = x[wv_mirror(1 - 2 * i, 2 * n)];
    even[n - 1 + i] = x[wv_mirror(2 * (n - 1 + i), 2 * n)];
    odd[n - 1 + i] = x[wv_mirror(2 * (n - 1 + i) + 1, 2 * n)];
  }
  memset(low, 0, (size_t)n * sizeof(*low));
  memset(high, 0, (size_t)n * sizeof(*high));
  for (int side = 0; side < 2; ++side) {
    const int half = side ? b->highs : b->lows;
    const float *taps = side ? b->high : b->low;
    float *restrict out = side ? high : low;
    // tap t is for sample 2 i + first, and its twin for 2 i + second
    for (int t = 0; t < half; ++t) {
      const int first = t - (half - 1), second = half - t;
      const float *restrict p =
          first & 1 ? odd + (first - 1) / 2 : even + first / 2;
      const float *restrict q =
          second & 1 ? odd + (second - 1) / 2 : even + second / 2;
      const float w = taps[t], v = side ? -w : w;
      for (int i = 0; i < n; ++i)
        out[i] += w * p[i] + v * q[i];
    }
  }
}

// One of the two filters down some columns. x has 2 rows rows, stride floats
// apart, and rows of them come out.
static void filter_columns(float *restrict out, size_t outStride,
                           const float *x, size_t stride, int rows, int cols,
                           const filter_bank *b, int high) {
  const int half = high ? b->highs : b->lows;
  const float *taps = high ? b->high : b->low;
  for (int i = 0; i < rows; ++i) {
    float *restrict row = out + (size_t)i * outStride;
    for (int c = 0; c < cols; ++c)
      row[c] = 0;
    for (int t = 0; t < half; ++t) {
      const float *restrict p =
          x + (size_t)wv_mirror(2 * i + t - (half - 1), 2 * rows) * stride;
      const float *restrict q =
          x + (size_t)wv_mirror(2 * i + half - t, 2 * rows) * stride;
      const float w = taps[t], v = high ? -w : w;
      for (int c = 0; c < cols; ++c)
        row[c] += w * p[c] + v * q[c];
    }
  }
}

// Splits a plane of 2 rows x 2 cols samples. LL takes its place, and hl, lh and
// hh get the others. half is as large as the plane, lines has 2 (2 cols + 2
// PAD).
static void split_plane(float *plane, float *hl, float *lh, float *hh, int rows,
                        int cols, const filter_bank *b, float *half,
                        float *lines) {
  const size_t wide = 2 * (size_t)cols, narrow = (size_t)cols;
  for (size_t y = 0; y < 2 * (size_t)rows; ++y)
    split_row(half + y * wide, half + y * wide + narrow, plane + y * wide, cols,
              b, lines, lines + wide + 2 * PAD);
  for (int c = 0; c < cols; c += TOGETHER) {
    const int n = wv_min(cols - c, TOGETHER);
    const float *low = half + c, *high = half + narrow + c;
    filter_columns(hl + c, narrow, high, wide, rows, n, b, 0);
    filter_columns(lh + c, narrow, low, wide, rows, n, b, 1);
    filter_columns(hh + c, narrow, high, wide, rows, n, b, 1);
    filter_columns(plane + c, narrow, low, wide, rows, n, b, 0);
  }
}

// halfSize and quarterSize get the low bands on the way, or are NULL
static int split_all(float *coef, float *halfSize, float *quarterSize,
                     const float *x, int planes, int rows, int cols, int depths,
                     filter_bank (*bank_of)(int pair)) {
  const size_t area = (size_t)rows * (size_t)cols;
  const size_t lowArea = area >> (2 * depths);
  float *low = malloc((2 * area + 4 * ((size_t)cols + 2 * PAD)) * sizeof(*low));
  if (low == NULL)
    return WV_MEMORY;
  float *half = low + area, *lines = half + area;
  for (size_t k = 0; k < (size_t)planes; ++k) {
    memcpy(low, x + k * area, area * sizeof(*low));
    for (int depth = 0; depth < depths; ++depth) {
      const filter_bank b = bank_of(depth > 0);
      const size_t plane = area >> (2 * (depth + 1)); // of a subband
      float *hl = coef + depth_start(planes, rows, cols, depth) + k * plane;
      float *lh = hl + (size_t)planes * plane;
      float *hh = lh + (size_t)planes * plane;
      split_plane(low, hl, lh, hh, rows >> (depth + 1), cols >> (depth + 1), &b,
                  half, lines);
      if (depth == 0 && halfSize != NULL)
        memcpy(halfSize + k * plane, low, plane * sizeof(*low));
      if (depth == 1 && quarterSize != NULL)
        memcpy(quarterSize + k * plane, low, plane * sizeof(*low));
    }
    memcpy(coef + k * lowArea, low, lowArea * sizeof(*low));
  }
  free(low);
  return WV_OK;
}

int wve_wave(float *coef, const float *x, int planes, int rows, int cols,
             int depths) {
  return split_all(coef, NULL, NULL, x, planes, rows, cols, depths,
                   analysis_bank);
}

int wve_wave_low(float *coef, float *half, float *quarter, const float *x,
                 int planes, int rows, int cols, int depths) {
  return split_all(coef, half, quarter, x, planes, rows, cols, depths,
                   analysis_bank);
}

int wve_wave_adjoint(float *coef, const float *x, int planes, int rows,
                     int cols, int depths) {
  return split_all(coef, NULL, NULL, x, planes, rows, cols, depths,
                   adjoint_bank);
}

void wve_wave_gains(double gain[WV_MAX_DEPTHS + 1][3], int depths) {
  memcpy(gain, WVE_GAINS[depths - 1], sizeof(WVE_GAINS[depths - 1]));
}

// 10/18, from coefficients to samples
//
// Two samples come out at a time, 2 p and 2 p + 1. The filters have an even
// length, so the taps of one of them are those of the other the other way
// round.

// Tap j for sample 2 p is of low coefficient p + 4 - j and high one p + 2 - j
typedef struct {
  float low[9], high[5];
} synthesis_taps;

static synthesis_taps synthesis_of(int pair) {
  synthesis_taps t;
  float low[18], high[10]; // the whole filters
  for (int i = 0; i < 9; ++i)
    low[i] = low[17 - i] = WVE_UP_LOW[pair][i];
  for (int i = 0; i < 5; ++i) {
    high[i] = WVE_UP_HIGH[pair][i];
    high[9 - i] = -high[i];
  }
  for (int j = 0; j < 9; ++j)
    t.low[j] = low[2 * j];
  for (int j = 0; j < 5; ++j)
    t.high[j] = high[2 * j];
  return t;
}

static void add_two(float *restrict even, float *restrict odd,
                    const float *restrict a, const float *restrict b, float w,
                    float v, int n) {
  for (int x = 0; x < n; ++x)
    even[x] += w * a[x];
  for (int x = 0; x < n; ++x)
    odd[x] += v * b[x];
}

// Makes n samples of the even row and of the odd one. low and high have the
// coefficients from p - 4 and from p - 2 on.
static void join_pair(float *restrict even, float *restrict odd,
                      const float *const *low, const float *const *high, int n,
                      const synthesis_taps *t) {
  memset(even, 0, (size_t)n * sizeof(*even));
  memset(odd, 0, (size_t)n * sizeof(*odd));
  for (int j = 0; j < 9; ++j)
    add_two(even, odd, low[8 - j], low[j], t->low[j], t->low[j], n);
  for (int j = 0; j < 5; ++j)
    add_two(even, odd, high[4 - j], high[j], t->high[j], -t->high[j], n);
}

// Two subbands of rows x cols to 2 rows. The mirror of the high one changes its
// sign, and lines has room for 5 rows that need it.
static void join_columns(float *out, const float *low, const float *high,
                         int rows, int cols, const synthesis_taps *t,
                         float *lines) {
  const size_t n = (size_t)cols;
  for (int p = 0; p < rows; ++p) {
    const float *lows[9], *highs[5];
    int sign;
    for (int j = 0; j < 9; ++j)
      lows[j] = low + (size_t)wv_mirror(p - 4 + j, rows) * n;
    for (int j = 0; j < 5; ++j) {
      highs[j] = high + (size_t)wv_mirror_signed(p - 2 + j, rows, &sign) * n;
      if (sign < 0) {
        float *opposite = lines + (size_t)j * n;
        for (int x = 0; x < cols; ++x)
          opposite[x] = -highs[j][x];
        highs[j] = opposite;
      }
    }
    join_pair(out + (size_t)(2 * p) * n, out + (size_t)(2 * p + 1) * n, lows,
              highs, cols, t);
  }
}

// n low and n high coefficients to a row of 2 n samples. lines has 4 (n + 2
// PAD) of them.
static void join_row(float *out, const float *low, const float *high, int n,
                     const synthesis_taps *t, float *lines) {
  float *a = lines + PAD, *b = a + n + 2 * PAD; // both with their mirror
  float *even = b + n + 2 * PAD, *odd = even + n + 2 * PAD;
  const float *lows[9], *highs[5];
  int sign;
  memcpy(a, low, (size_t)n * sizeof(*a));
  memcpy(b, high, (size_t)n * sizeof(*b));
  for (int i = 1; i <= 4; ++i) {
    a[-i] = low[wv_mirror(-i, n)];
    a[n - 1 + i] = low[wv_mirror(n - 1 + i, n)];
    b[-i] = high[wv_mirror_signed(-i, n, &sign)];
    b[-i] *= (float)sign;
    b[n - 1 + i] = high[wv_mirror_signed(n - 1 + i, n, &sign)];
    b[n - 1 + i] *= (float)sign;
  }
  for (int j = 0; j < 9; ++j)
    lows[j] = a - 4 + j;
  for (int j = 0; j < 5; ++j)
    highs[j] = b - 2 + j;
  join_pair(even, odd, lows, highs, n, t);
  for (int i = 0; i < n; ++i) {
    out[2 * i] = even[i];
    out[2 * i + 1] = odd[i];
  }
}

int wve_wave_back(float *x, const float *coef, int planes, int rows, int cols,
                  int depths) {
  const size_t area = (size_t)rows * (size_t)cols;
  const size_t lowArea = area >> (2 * depths);
  float *left =
      malloc((2 * area + 8 * ((size_t)cols + 2 * PAD)) * sizeof(*left));
  if (left == NULL)
    return WV_MEMORY;
  float *right = left + area, *lines = right + area;
  for (size_t k = 0; k < (size_t)planes; ++k) {
    float *plane = x + k * area;
    memcpy(plane, coef + k * lowArea, lowArea * sizeof(*plane));
    for (int depth = depths - 1; depth >= 0; --depth) {
      const synthesis_taps t = synthesis_of(depth > 0);
      const int m = rows >> (depth + 1), n = cols >> (depth + 1);
      const size_t part = (size_t)m * (size_t)n;
      const float *hl =
          coef + depth_start(planes, rows, cols, depth) + k * part;
      const float *lh = hl + (size_t)planes * part;
      const float *hh = lh + (size_t)planes * part;
      join_columns(left, plane, lh, m, n, &t, lines);
      join_columns(right, hl, hh, m, n, &t, lines);
      for (size_t y = 0; y < 2 * (size_t)m; ++y)
        join_row(plane + y * 2 * (size_t)n, left + y * (size_t)n,
                 right + y * (size_t)n, n, &t, lines);
    }
  }
  free(left);
  return WV_OK;
}

// 9/7, by lifting
//
// The samples go apart in even and odd ones. Four times one of the halves gets
// a multiple of its neighbours in the other, and then the even ones are low and
// the odd ones high. The way back takes the four steps off, the last one first.

static void lift(float *restrict to, const float *restrict a,
                 const float *restrict b, float w, int n) {
  for (int x = 0; x < n; ++x)
    to[x] += w * (a[x] + b[x]);
}

static void lift_columns(float *even, float *odd, int rows, int cols,
                         int back) {
  const size_t n = (size_t)cols;
  for (int i = 0; i < 4; ++i) {
    const int step = back ? 3 - i : i;
    const float w = back ? -WVE_LIFT_97[step] : WVE_LIFT_97[step];
    for (int y = 0; y < rows; ++y) {
      const size_t at = (size_t)y * n;
      if (step & 1) // the even rows get the odd ones at both sides
        lift(even + at, odd + (size_t)(y ? y - 1 : 0) * n, odd + at, w, cols);
      else
        lift(odd + at, even + at,
             even + (size_t)(y + 1 < rows ? y + 1 : rows - 1) * n, w, cols);
    }
  }
}

static void lift_row(float *even, float *odd, int n, int back) {
  for (int i = 0; i < 4; ++i) {
    const int step = back ? 3 - i : i;
    const float w = back ? -WVE_LIFT_97[step] : WVE_LIFT_97[step];
    if (step & 1) {
      even[0] += w * 2 * odd[0];
      for (int x = 1; x < n; ++x)
        even[x] += w * (odd[x - 1] + odd[x]);
    } else {
      for (int x = 0; x + 1 < n; ++x)
        odd[x] += w * (even[x] + even[x + 1]);
      odd[n - 1] += w * 2 * even[n - 1];
    }
  }
}

// The four quarters of a plane while it is lifted, one after the other. They
// are its even and odd rows and columns before, and its subbands after.
typedef struct {
  float *ll, *lh, *hl, *hh;
} quarters;

static quarters quarters_of(float *room, size_t plane) {
  const quarters q = {room, room + plane, room + 2 * plane, room + 3 * plane};
  return q;
}

// Splits a plane of 2 rows x 2 cols samples. LL takes its place.
static void split_plane97(float *plane, float *hl, float *lh, float *hh,
                          int rows, int cols, const quarters *q) {
  const size_t part = (size_t)rows * (size_t)cols;
  for (int y = 0; y < 2 * rows; ++y) {
    const float *row = plane + (size_t)y * 2 * (size_t)cols;
    const size_t at = (size_t)(y / 2) * (size_t)cols;
    float *even = (y & 1 ? q->lh : q->ll) + at;
    float *odd = (y & 1 ? q->hh : q->hl) + at;
    for (int i = 0; i < cols; ++i) {
      even[i] = row[2 * i];
      odd[i] = row[2 * i + 1];
    }
    lift_row(even, odd, cols, 0);
  }
  lift_columns(q->ll, q->lh, rows, cols, 0);
  lift_columns(q->hl, q->hh, rows, cols, 0);
  for (size_t i = 0; i < part; ++i) {
    plane[i] = q->ll[i] * (WVE_GAIN_97 * WVE_GAIN_97);
    lh[i] = q->lh[i];
    hl[i] = q->hl[i];
    hh[i] = q->hh[i] * (1 / (WVE_GAIN_97 * WVE_GAIN_97));
  }
}

// The way back. plane has LL and gets 2 rows x 2 cols samples.
static void join_plane97(float *plane, const float *hl, const float *lh,
                         const float *hh, int rows, int cols,
                         const quarters *q) {
  const size_t part = (size_t)rows * (size_t)cols;
  for (size_t i = 0; i < part; ++i) {
    q->ll[i] = plane[i] * (1 / (WVE_GAIN_97 * WVE_GAIN_97));
    q->lh[i] = lh[i];
    q->hl[i] = hl[i];
    q->hh[i] = hh[i] * (WVE_GAIN_97 * WVE_GAIN_97);
  }
  lift_columns(q->ll, q->lh, rows, cols, 1);
  lift_columns(q->hl, q->hh, rows, cols, 1);
  for (int y = 0; y < 2 * rows; ++y) {
    float *row = plane + (size_t)y * 2 * (size_t)cols;
    const size_t at = (size_t)(y / 2) * (size_t)cols;
    float *even = (y & 1 ? q->lh : q->ll) + at;
    float *odd = (y & 1 ? q->hh : q->hl) + at;
    lift_row(even, odd, cols, 1);
    for (int i = 0; i < cols; ++i) {
      row[2 * i] = even[i];
      row[2 * i + 1] = odd[i];
    }
  }
}

int wve_wave97(float *coef, const float *x, int planes, int rows, int cols,
               int depths) {
  const size_t area = (size_t)rows * (size_t)cols;
  const size_t lowArea = area >> (2 * depths);
  float *low = malloc(2 * area * sizeof(*low));
  if (low == NULL)
    return WV_MEMORY;
  for (size_t k = 0; k < (size_t)planes; ++k) {
    memcpy(low, x + k * area, area * sizeof(*low));
    for (int depth = 0; depth < depths; ++depth) {
      const size_t plane = area >> (2 * (depth + 1));
      const quarters q = quarters_of(low + area, plane);
      float *hl = coef + depth_start(planes, rows, cols, depth) + k * plane;
      float *lh = hl + (size_t)planes * plane;
      float *hh = lh + (size_t)planes * plane;
      split_plane97(low, hl, lh, hh, rows >> (depth + 1), cols >> (depth + 1),
                    &q);
    }
    memcpy(coef + k * lowArea, low, lowArea * sizeof(*low));
  }
  free(low);
  return WV_OK;
}

int wve_wave97_back(float *x, const float *coef, int planes, int rows, int cols,
                    int depths) {
  const size_t area = (size_t)rows * (size_t)cols;
  const size_t lowArea = area >> (2 * depths);
  float *room = malloc(area * sizeof(*room));
  if (room == NULL)
    return WV_MEMORY;
  for (size_t k = 0; k < (size_t)planes; ++k) {
    memcpy(x + k * area, coef + k * lowArea, lowArea * sizeof(*x));
    for (int depth = depths - 1; depth >= 0; --depth) {
      const size_t plane = area >> (2 * (depth + 1));
      const quarters q = quarters_of(room, plane);
      const float *hl =
          coef + depth_start(planes, rows, cols, depth) + k * plane;
      const float *lh = hl + (size_t)planes * plane;
      const float *hh = lh + (size_t)planes * plane;
      join_plane97(x + k * area, hl, lh, hh, rows >> (depth + 1),
                   cols >> (depth + 1), &q);
    }
  }
  free(room);
  return WV_OK;
}
