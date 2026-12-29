// The log cost of log_cost.h in three parts.
//
// - The cells, which are covariances of the bands over 4 x 4 or 2 x 2
//   coefficients, and how a matrix turns them.
// - Sums of logarithms. The terms are multiplied instead, and only the product
//   needs a logarithm. A float would overflow, so after every product its power
//   of two goes to an integer and a mantissa from 1 to 2 remains.
// - The fit of a matrix. It takes the rows two by two and turns each pair by
//   the angle with the lowest cost, over and over. Nothing but the pair
//   changes, so one angle at a time is an easy search, see the comment there.

#include "log_cost.h"
#include "algebra.h"
#include "codecs/wavelet/decode/tile.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MOST_PAIRS (WV_MAX_BANDS * (WV_MAX_BANDS + 1) / 2)
#define CACHED 1024 // values of a row that stay in the first cache

// cells

wve_cells wve_cells_make(int bands, size_t count) {
  // The stride is a multiple of a page plus a few lines, or all the rows would
  // fall on the same sets of the cache
  wve_cells cells = {bands, count, (count + 1023) / 1024 * 1024 + 80, NULL,
                     NULL};
  cells.block = malloc(WV_ALIGN + (size_t)wve_pairs(bands) * cells.stride *
                                      sizeof(*cells.covariance));
  if (cells.block != NULL)
    cells.covariance = wv_aligned(cells.block);
  return cells;
}

wve_cells wve_cells_part(const wve_cells *cells, size_t first, size_t count) {
  const wve_cells part = {cells->bands, count, cells->stride,
                          cells->covariance + first, NULL};
  return part;
}

// The row of a pair of bands
static float *row_of(const wve_cells *cells, int i, int j) {
  return cells->covariance +
         (size_t)wve_pair(cells->bands, i, j) * cells->stride;
}

static void add_products(float *restrict sum, const float *restrict a,
                         const float *restrict b, int n) {
  for (int i = 0; i < n; ++i)
    sum[i] += a[i] * b[i];
}

static void add_neighbours(float *restrict out, const float *restrict in,
                           int n) {
  for (int i = 0; i < n; ++i)
    out[i] = in[2 * i] + in[2 * i + 1];
}

// Spreads a row of cells, so that the ones with the same place in their square
// stand together. across is how many cells a square has in a row.
static void sort_by_place(float *out, size_t squares, const float *in, int cols,
                          int across, float scale) {
  for (int place = 0; place < across; ++place)
    for (int i = 0; i < cols; ++i)
      out[(size_t)place * squares + (size_t)i] = scale * in[i * across + place];
}

// The mean product of bands a and b in every cell
static void fill_pair(float *out, const float *a, const float *b,
                      const wve_grid *grid) {
  const int rows = grid->rows / grid->squareSide; // of squares
  const int cols = grid->cols / grid->squareSide;
  const int across = grid->squareSide / grid->cellSide;
  const int width = cols * grid->squareSide; // coefficients
  const size_t squares = (size_t)rows * (size_t)cols;
  const float scale = 1.0f / (float)(grid->cellSide * grid->cellSide);
  float sum[2][WV_MAX_TILE_SIDE];
  for (int y = 0; y < rows * across; ++y) { // rows of cells
    int now = 0;
    memset(sum[0], 0, (size_t)width * sizeof(sum[0][0]));
    for (int i = 0; i < grid->cellSide; ++i) {
      const size_t row = (size_t)(y * grid->cellSide + i) * (size_t)grid->cols;
      add_products(sum[0], a + row, b + row, width);
    }
    for (int side = grid->cellSide, n = width / 2; side > 1;
         side /= 2, n /= 2, now ^= 1)
      add_neighbours(sum[now ^ 1], sum[now], n);
    sort_by_place(out + (size_t)(y % across * across) * squares +
                      (size_t)(y / across) * (size_t)cols,
                  squares, sum[now], cols, across, scale);
  }
}

size_t wve_cells_fill(wve_cells *cells, size_t first, const float *subband,
                      size_t plane, const wve_grid *grid) {
  const int across = grid->squareSide / grid->cellSide;
  for (int i = 0; i < cells->bands; ++i)
    for (int j = i; j < cells->bands; ++j)
      fill_pair(row_of(cells, i, j) + first, subband + (size_t)i * plane,
                subband + (size_t)j * plane, grid);
  return (size_t)(grid->rows / grid->squareSide) *
         (size_t)(grid->cols / grid->squareSide) * (size_t)(across * across);
}

// The covariance of components a and b is a sum over the pairs of bands. These
// are its weights.
static void pair_weights(double *weight, const double *a, const double *b,
                         int bands) {
  for (int i = 0; i < bands; ++i)
    for (int j = i; j < bands; ++j)
      weight[wve_pair(bands, i, j)] =
          i == j ? a[i] * b[i] : a[i] * b[j] + a[j] * b[i];
}

void wve_cells_turn(wve_cells *out, const wve_cells *in, const double *M) {
  const int bands = in->bands;
  double weight[MOST_PAIRS];
  for (size_t at = 0; at < in->count; at += CACHED)
    for (int i = 0; i < bands; ++i)
      for (int j = i; j < bands; ++j) {
        pair_weights(weight, M + i * bands, M + j * bands, bands);
        wve_apply(row_of(out, i, j) + at, 0, weight, 1, wve_pairs(bands),
                  in->covariance + at, in->stride,
                  wv_min_size(CACHED, in->count - at));
      }
}

void wve_cells_sample(wve_cells *out, const wve_cells *in, size_t most) {
  const int pairs = wve_pairs(in->bands);
  out->count = wv_min_size(in->count, most);
  for (int p = 0; p < pairs; ++p) {
    float *to = out->covariance + (size_t)p * out->stride;
    const float *from = in->covariance + (size_t)p * in->stride;
    for (size_t i = 0; i < out->count; ++i)
      to[i] = from[wve_spread(i, out->count, in->count)];
  }
}

void wve_energies(float *energy, size_t stride, const double *M, int components,
                  const wve_cells *cells) {
  double weight[WV_MAX_BANDS * MOST_PAIRS];
  const int bands = cells->bands, pairs = wve_pairs(bands);
  for (int c = 0; c < components; ++c)
    pair_weights(weight + c * pairs, M + c * bands, M + c * bands, bands);
  wve_apply(energy, stride, weight, components, pairs, cells->covariance,
            cells->stride, cells->count);
}

// sums of logarithms

#define LANES 64 // products that grow side by side

static inline uint32_t bits_of(float x) {
  uint32_t bits;
  memcpy(&bits, &x, sizeof(bits));
  return bits;
}

// The power of two of a positive number, plus 127
static inline int32_t exponent_of(float x) {
  return (int32_t)(bits_of(x) >> 23);
}

static inline float mantissa_of(float x) {
  const uint32_t bits = (bits_of(x) & 0x7fffffu) | 0x3f800000u;
  float mantissa;
  memcpy(&mantissa, &bits, sizeof(mantissa));
  return mantissa;
}

typedef struct {
  int32_t exponent[LANES]; // with the 127 of every product
  float mantissa[LANES];
} products;

static void clear(products *p) {
  for (int i = 0; i < LANES; ++i) {
    p->exponent[i] = 0;
    p->mantissa[i] = 1;
  }
}

// The logarithm of all the products together, after so many rounds
static double read_products(const products *p, size_t rounds) {
  double exponent = 0, mantissa = 1;
  for (int i = 0; i < LANES; ++i) {
    exponent += p->exponent[i];
    mantissa *= p->mantissa[i];
  }
  return exponent - 127.0 * LANES * (double)rounds + log2(mantissa);
}

// 1 + energy / noise. An energy under 0 comes from the rounding.
static inline float term(float energy, float perNoise) {
  return 1 + (energy > 0 ? energy : 0) * perNoise;
}

static void multiply_two(products *restrict p, const float *restrict energy,
                         float perNoise) {
  for (int i = 0; i < LANES; ++i) {
    const float x = p->mantissa[i] * term(energy[i], perNoise) *
                    term(energy[i + LANES], perNoise);
    p->exponent[i] += exponent_of(x);
    p->mantissa[i] = mantissa_of(x);
  }
}

double wve_log_sum(const float *energy, size_t n, double noise) {
  const float perNoise = (float)(1 / noise);
  products p;
  size_t at = 0, rounds = 0;
  clear(&p);
  for (; at + 2 * LANES <= n; at += 2 * LANES, ++rounds)
    multiply_two(&p, energy + at, perNoise);
  if (at < n) { // zeros after the end add nothing
    float last[2 * LANES] = {0};
    memcpy(last, energy + at, (n - at) * sizeof(*energy));
    multiply_two(&p, last, perNoise);
    ++rounds;
  }
  return read_products(&p, rounds);
}

void wve_logs_clear(wve_logs *logs) {
  logs->terms = 0;
  for (size_t i = 0; i < logs->count; ++i) {
    logs->exponent[i] = 0;
    logs->mantissa[i] = 1;
  }
}

static void multiply_terms(float *restrict mantissa, int32_t *restrict exponent,
                           const float *restrict energy, float perNoise,
                           size_t n) {
  for (size_t i = 0; i < n; ++i) {
    const float x = mantissa[i] * term(energy[i], perNoise);
    exponent[i] += exponent_of(x);
    mantissa[i] = mantissa_of(x);
  }
}

void wve_logs_add(wve_logs *logs, const float *energy, double noise) {
  multiply_terms(logs->mantissa, logs->exponent, energy, (float)(1 / noise),
                 logs->count);
  logs->terms++;
}

// log2 of a mantissa, good to 1e-7. It is the series of the area tangent around
// the root of 2.
static inline float log2_of_mantissa(float x) {
  const float root = 1.41421356f, y = (x - root) / (x + root), z = y * y;
  return 0.5f + y * (2.88539008f +
                     z * (0.961796694f + z * (0.577078016f + z * 0.41219858f)));
}

static void add_logs(float *restrict out, const float *restrict mantissa,
                     const int32_t *restrict exponent, int32_t bias,
                     float weight, size_t n) {
  for (size_t i = 0; i < n; ++i)
    out[i] +=
        weight * ((float)(exponent[i] - bias) + log2_of_mantissa(mantissa[i]));
}

void wve_logs_read(float *out, const wve_logs *logs, double weight) {
  add_logs(out, logs->mantissa, logs->exponent, 127 * logs->terms,
           (float)weight, logs->count);
}

// the fit
//
// Two rows of the matrix give two components with the energies a and d in a
// cell and the product b. Turning the pair by an angle t moves a and d along a
// circle, to m + w and m - w, with
//
//   m = (a + d) / 2,   w = p cos 2t + q sin 2t,   p = (a - d) / 2,   q = b.
//
// The two logarithms add up to that of (noise + m)^2 - w^2, so the part of the
// cost that depends on the angle is
//
//   the sum over the cells of log2(1 - (w / (noise + m))^2).
//
// p and q divided by noise + m are computed once for a pair, and then every
// angle costs a pass over two rows. The search is over 2t, and half a turn of
// it only changes the sign of w, so half a turn is all there is to look at.

#define BLOCK (4 * LANES)  // cells that one round multiplies
#define ANGLES 4           // that one pass over the cells tries
#define STEPS (2 * ANGLES) // of the wide search, in half a turn
#define STILL 0.004        // a sweep without a larger angle is the last one
#define PI 3.14159265358979323846

// p and q of every cell, over noise + m
typedef struct {
  const float *p, *q;
  size_t count; // a multiple of BLOCK
} circles;

static void find_circles(float *restrict p, float *restrict q,
                         const float *restrict a, const float *restrict b,
                         const float *restrict d, float noise, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    const float x = a[i] > 0 ? a[i] : 0, y = d[i] > 0 ? d[i] : 0;
    const float scale = 1 / (2 * noise + x + y);
    p[i] = (x - y) * scale;
    q[i] = 2 * b[i] * scale;
  }
}

static void multiply_circles(products *restrict all, const float *restrict p,
                             const float *restrict q, size_t n,
                             const float *restrict cosine,
                             const float *restrict sine) {
  for (size_t at = 0; at < n; at += BLOCK)
    for (int a = 0; a < ANGLES; ++a) {
      const float c = cosine[a], s = sine[a];
      float v[BLOCK];
      for (int i = 0; i < BLOCK; ++i) {
        const float w = p[at + (size_t)i] * c + q[at + (size_t)i] * s;
        const float u = 1 - w * w;
        v[i] = u > 0x1p-30f ? u : 0x1p-30f;
      }
      for (int i = 0; i < LANES; ++i) {
        const float x = all[a].mantissa[i] * v[i] * v[i + LANES] *
                        v[i + 2 * LANES] * v[i + 3 * LANES];
        all[a].exponent[i] += exponent_of(x);
        all[a].mantissa[i] = mantissa_of(x);
      }
    }
}

// The cost at ANGLES values of 2t
static void cost_at(double *cost, const double *angle, const circles *cells) {
  products all[ANGLES];
  float cosine[ANGLES], sine[ANGLES];
  for (int a = 0; a < ANGLES; ++a) {
    clear(all + a);
    cosine[a] = (float)cos(angle[a]);
    sine[a] = (float)sin(angle[a]);
  }
  multiply_circles(all, cells->p, cells->q, cells->count, cosine, sine);
  for (int a = 0; a < ANGLES; ++a)
    cost[a] = read_products(all + a, cells->count / BLOCK);
}

// An angle with its cost and that of the angles a step before and after it
typedef struct {
  double angle, step, before, here, after;
} valley;

// The lowest point of the parabola through the three costs, at most a step away
static double bottom_of(const valley *v) {
  const double bend = v->before - 2 * v->here + v->after;
  const double x = bend > 0 ? (v->before - v->after) / (2 * bend) : 0;
  return v->angle + v->step * (x < -1 ? -1 : x > 1 ? 1 : x);
}

// Goes over half a turn. *zero is the cost of not turning at all.
static valley search_all(double *zero, const circles *cells) {
  double angle[STEPS], cost[STEPS];
  int best = 0;
  for (int i = 0; i < STEPS; ++i)
    angle[i] = (i <= STEPS / 2 ? i : i - STEPS) * (PI / STEPS);
  cost_at(cost, angle, cells);
  cost_at(cost + ANGLES, angle + ANGLES, cells);
  for (int i = 1; i < STEPS; ++i)
    best = cost[i] < cost[best] ? i : best;
  *zero = cost[0];
  const valley v = {angle[best], PI / STEPS, cost[(best + STEPS - 1) % STEPS],
                    cost[best], cost[(best + 1) % STEPS]};
  return v;
}

// The same valley in steps of a third. Two new angles go at each side.
static void refine(valley *v, const circles *cells) {
  double angle[ANGLES], found[ANGLES];
  int best = 3;
  v->step /= 3;
  for (int i = 0; i < ANGLES; ++i)
    angle[i] = v->angle + (i < 2 ? i - 2 : i - 1) * v->step;
  cost_at(found, angle, cells);
  const double cost[7] = {v->before, found[0], found[1], v->here,
                          found[2],  found[3], v->after};
  for (int i = 1; i < 6; ++i)
    best = cost[i] < cost[best] ? i : best;
  v->angle += (best - 3) * v->step;
  v->before = cost[best - 1];
  v->here = cost[best];
  v->after = cost[best + 1];
}

// Around the bottom of the parabola, in steps of an eighth
static void refine_bottom(valley *v, const circles *cells) {
  const double at = bottom_of(v), step = v->step / 8;
  const double angle[ANGLES] = {at - step, at, at + step, at};
  double cost[ANGLES];
  cost_at(cost, angle, cells);
  *v = (valley){at, step, cost[0], cost[1], cost[2]};
}

// Around no turn at all. Returns 0 when that is not the bottom of anything, or
// when a quarter of a turn is better. No angle is further than that one,
// because the cost repeats every half turn.
static int search_near(valley *v, const circles *cells) {
  const double step = PI / 24, angle[ANGLES] = {-step, 0, step, PI / 2};
  double cost[ANGLES];
  cost_at(cost, angle, cells);
  *v = (valley){0, step, cost[0], cost[1], cost[2]};
  return cost[1] <= cost[0] && cost[1] <= cost[2] && cost[1] <= cost[3];
}

// The value of 2t with the lowest cost, 0 when no other one is better
static double best_angle(const circles *cells, int near) {
  double zero;
  valley v;
  if (near && search_near(&v, cells))
    zero = v.here;
  else {
    v = search_all(&zero, cells);
    refine(&v, cells);
    refine(&v, cells);
  }
  refine_bottom(&v, cells);
  return v.here < zero ? bottom_of(&v) : 0;
}

static void turn_rows(float *restrict x, float *restrict y, float cosine,
                      float sine, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    const float a = x[i], b = y[i];
    x[i] = cosine * a + sine * b;
    y[i] = cosine * b - sine * a;
  }
}

// The energies a and d of a pair and its product b, with the cosine and the
// sine of 2t
static void turn_energies(float *restrict a, float *restrict b,
                          float *restrict d, float cosine, float sine,
                          size_t n) {
  for (size_t i = 0; i < n; ++i) {
    const float m = 0.5f * (a[i] + d[i]), p = 0.5f * (a[i] - d[i]);
    const float w = p * cosine + b[i] * sine;
    b[i] = b[i] * cosine - p * sine;
    a[i] = m + w;
    d[i] = m - w;
  }
}

// Turns rows i and j of M by an angle, and the cells with them
static void turn_pair(double *M, wve_cells *cells, int i, int j, double angle) {
  const double cosine = cos(angle), sine = sin(angle);
  const int bands = cells->bands;
  for (int k = 0; k < bands; ++k) {
    const double a = M[i * bands + k], b = M[j * bands + k];
    M[i * bands + k] = cosine * a + sine * b;
    M[j * bands + k] = cosine * b - sine * a;
    if (k != i && k != j)
      turn_rows(row_of(cells, i, k), row_of(cells, j, k), (float)cosine,
                (float)sine, cells->count);
  }
  turn_energies(row_of(cells, i, i), row_of(cells, i, j), row_of(cells, j, j),
                (float)cos(2 * angle), (float)sin(2 * angle), cells->count);
}

void wve_log_fit(double *M, wve_cells *cells, double noise, int wide, int near,
                 float *work) {
  const size_t count = (cells->count + BLOCK - 1) / BLOCK * BLOCK;
  float *p = work, *q = work + count;
  const circles all = {p, q, count};
  for (size_t i = cells->count; i < count; ++i)
    p[i] = q[i] = 0;
  for (int sweep = 0; sweep < wide + near; ++sweep) {
    double largest = 0;
    for (int i = 0; i < cells->bands; ++i)
      for (int j = i + 1; j < cells->bands; ++j) {
        double angle;
        find_circles(p, q, row_of(cells, i, i), row_of(cells, i, j),
                     row_of(cells, j, j), (float)noise, cells->count);
        angle = best_angle(&all, sweep >= wide) / 2;
        if (angle != 0)
          turn_pair(M, cells, i, j, angle);
        largest = fabs(angle) > largest ? fabs(angle) : largest;
      }
    if (largest < STILL)
      break;
  }
}

static double sum_of(const float *x, size_t n) {
  double sum = 0;
  for (size_t at = 0; at < n; at += CACHED) {
    const size_t len = wv_min_size(CACHED, n - at);
    float lane[16] = {0};
    size_t i = 0;
    for (; i + 16 <= len; i += 16)
      for (size_t l = 0; l < 16; ++l)
        lane[l] += x[at + i + l];
    for (; i < len; ++i)
      sum += x[at + i];
    for (int l = 0; l < 16; ++l)
      sum += lane[l];
  }
  return sum;
}

static void swap(double *a, double *b) {
  const double x = *a;
  *a = *b;
  *b = x;
}

void wve_log_order(double *M, const wve_cells *cells) {
  const int bands = cells->bands;
  double energy[WV_MAX_BANDS];
  for (int i = 0; i < bands; ++i)
    energy[i] = sum_of(row_of(cells, i, i), cells->count);
  for (int i = 1; i < bands; ++i)
    for (int j = i; j > 0 && energy[j] > energy[j - 1]; --j) {
      swap(&energy[j], &energy[j - 1]);
      for (int k = 0; k < bands; ++k)
        swap(&M[j * bands + k], &M[(j - 1) * bands + k]);
    }
}
