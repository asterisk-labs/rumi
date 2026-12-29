// How the references predict a tile, if they do.
//
// A reference is a band of an earlier group, already decoded and brought to the
// grid of the tile by wv_ref_reduce. The edges of the ground are at the same
// places in both, so a good part of the detail of a band can be said from its
// references,
//
//   prediction of band b at pixel p =
//     the sum over the references r and the places u of a window around p
//     of weight[b][r][u] times reference r at p + u,
//
// and only the difference is coded. This file finds the weights, which go in
// the header, and says whether they are worth their bits. It takes three steps.
//
// 1. keep_detail leaves only the three finest depths of the bands and of the
//    references. The slow changes of brightness are cheap to code and would
//    rule the fit.
// 2. fit_weights finds the weights with the least squared error for windows of
//    1, 3 and 5 pixels. The normal equations A w = b are the same ones for all
//    the bands, A has the products of the references with each other and b
//    those with each band. A small window is a part of the equations of a large
//    one, so sum_equations runs once.
// 3. price_weights takes the prediction from the bands as the decoder will do
//    it and counts the bits of the rest with the log cost, see log_cost.h. The
//    weights add theirs. The choice is the cheapest form, or none.

#include "algebra.h"
#include "log_cost.h"
#include "trial.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FIT_CELLS 8192   // most cells that a matrix is fitted to
#define CHUNK 1024       // cells that are priced at a time
#define UNKNOWNS 128     // most weights of a band
#define NOISE_FLOOR 0.15 // the noise of the log cost, in squared steps
#define DETAIL_DEPTHS 3  // the finest ones, that the weights are fitted to
#define MATRIX (WV_MAX_BANDS * WV_MAX_BANDS)

// What all the steps share. x and coef have a plane for every reference and
// then one for every band.
typedef struct {
  int bands, refs, paddedRows, paddedCols, depths;
  size_t area;
  double noise;
  const uint8_t *hasData; // NULL when all the pixels count
  float *x, *coef;
  wve_cells cells, sample;
  float *fitWork, *energy;
  int32_t *prediction;
  void *decoderWork; // of wv_predict
} search;

static void free_search(search *s) {
  free(s->x);
  free(s->coef);
  free(s->cells.block);
  free(s->sample.block);
  free(s->fitWork);
  free(s->energy);
  free(s->prediction);
  free(s->decoderWork);
}

static int make_search(search *s) {
  const size_t planes = (size_t)(s->bands + s->refs);
  // cells of 4 x 4, and of 2 x 2 at the coarsest of 5 depths
  const size_t cells = s->area / 16 + s->area / 256;
  const size_t fitted = wv_min_size(FIT_CELLS, cells);
  s->x = malloc(planes * s->area * sizeof(*s->x));
  s->coef = malloc(planes * s->area * sizeof(*s->coef));
  s->cells = wve_cells_make(s->bands, cells);
  s->sample = wve_cells_make(s->bands, fitted);
  s->fitWork = malloc((2 * fitted + 512) * sizeof(*s->fitWork));
  s->energy = malloc((size_t)s->bands * CHUNK * sizeof(*s->energy));
  s->prediction = malloc((size_t)s->bands * s->area * sizeof(*s->prediction));
  s->decoderWork = malloc(wv_predict_work());
  return s->x && s->coef && s->cells.covariance && s->sample.covariance &&
                 s->fitWork && s->energy && s->prediction && s->decoderWork
             ? WV_OK
             : WV_MEMORY;
}

// the equations

// Leaves in x the detail of the references and of the bands, 0 where nothing
// counts
static int keep_detail(search *s, const uint16_t *refPixels,
                       const float *signal) {
  const int planes = s->refs + s->bands;
  const size_t all = (size_t)planes * s->area;
  const size_t first = (size_t)s->refs * s->area; // of the bands
  int e;
  for (size_t i = 0; i < first; ++i)
    s->x[i] = (float)(refPixels[i] - 32768);
  memcpy(s->x + first, signal, (size_t)s->bands * s->area * sizeof(*signal));
  e = wve_wave97(s->coef, s->x, planes, s->paddedRows, s->paddedCols,
                 DETAIL_DEPTHS);
  if (e != WV_OK)
    return e;
  memset(s->coef, 0, (all >> (2 * DETAIL_DEPTHS)) * sizeof(*s->coef));
  e = wve_wave97_back(s->x, s->coef, planes, s->paddedRows, s->paddedCols,
                      DETAIL_DEPTHS);
  for (size_t i = 0; i < all && s->hasData != NULL; ++i)
    s->x[i] = s->hasData[i % s->area] ? s->x[i] : 0;
  return e;
}

static double dot(const float *a, const float *b, int n) {
  float lane[16] = {0};
  double sum = 0;
  int i = 0;
  for (; i + 16 <= n; i += 16)
    for (int l = 0; l < 16; ++l)
      lane[l] += a[i + l] * b[i + l];
  for (; i < n; ++i)
    sum += (double)a[i] * b[i];
  for (int l = 0; l < 16; ++l)
    sum += lane[l];
  return sum;
}

// The normal equations of the weights of a window, reference after reference
// and row by row in the window. They add up the pixels of the tile that have a
// whole window around.
typedef struct {
  int refs, bands, window, count;    // count weights for each band
  double a[UNKNOWNS * UNKNOWNS];     // of references with references
  double b[WV_MAX_BANDS * UNKNOWNS]; // of bands with references, a row a band
} equations;

// Two weights at the places u and v of a window need the sum over the pixels p
// of f(p + u) g(p + v). It only depends on the distance d = v - u, but for the
// pixels at the borders. So this function takes one distance and sets sum[u]
// for all the places u that keep u + d in the window. A row of products serves
// them all, but for its first and last ones.
static void sum_products(double sum[WV_MAX_WINDOW_PIXELS], const search *s,
                         const float *f, const float *g, int reach, int dy,
                         int dx) {
  const int window = 2 * reach + 1;
  const int firstY = dy < 0 ? -dy : 0, lastY = 2 * reach - (dy > 0 ? dy : 0);
  const int firstX = dx < 0 ? -dx : 0, lastX = 2 * reach - (dx > 0 ? dx : 0);
  const int rows = s->paddedRows - 2 * reach, cols = s->paddedCols - 2 * reach;
  memset(sum, 0, WV_MAX_WINDOW_PIXELS * sizeof(*sum));
  for (int y = firstY; y < rows + lastY; ++y) {
    const float *p = f + (size_t)y * (size_t)s->paddedCols;
    const float *q = g + (size_t)(y + dy) * (size_t)s->paddedCols;
    // The columns that count for every x, and the loops add the others. dx may
    // be negative, so it goes in the index, where i + dx is not.
    const double shared =
        dot(p + lastX, q + (lastX + dx), cols + firstX - lastX);
    for (int x = firstX; x <= lastX; ++x) {
      double row = shared;
      for (int i = x; i < lastX; ++i)
        row += (double)p[i] * q[i + dx];
      for (int i = cols + firstX; i < cols + x; ++i)
        row += (double)p[i] * q[i + dx];
      for (int i = firstY; i <= lastY; ++i)
        sum[i * window + x] += y >= i && y < rows + i ? row : 0;
    }
  }
}

// Fills the part of a for the references j and k
static void sum_ref_products(equations *q, const search *s, int j, int k) {
  const int window = q->window, reach = window / 2, places = window * window;
  double sum[WV_MAX_WINDOW_PIXELS];
  for (int dy = -2 * reach; dy <= 2 * reach; ++dy)
    for (int dx = -2 * reach; dx <= 2 * reach; ++dx) {
      sum_products(sum, s, s->x + (size_t)j * s->area,
                   s->x + (size_t)k * s->area, reach, dy, dx);
      for (int u = 0; u < places; ++u) {
        const int y = u / window + dy, x = u % window + dx;
        const int row = j * places + u, col = k * places + y * window + x;
        if (y >= 0 && y < window && x >= 0 && x < window)
          q->a[row * q->count + col] = q->a[col * q->count + row] = sum[u];
      }
    }
}

// Fills the row of b for a band
static void sum_band_products(equations *q, const search *s, int band) {
  const int window = q->window, reach = window / 2, places = window * window;
  const size_t cols = (size_t)s->paddedCols;
  const float *target = s->x + (size_t)(s->refs + band) * s->area;
  for (int u = 0; u < q->count; ++u) {
    const float *ref = s->x + (size_t)(u / places) * s->area +
                       (size_t)(u % places / window) * cols +
                       u % places % window;
    double sum = 0;
    for (int y = 0; y < s->paddedRows - 2 * reach; ++y)
      sum += dot(target + (size_t)(y + reach) * cols + reach,
                 ref + (size_t)y * cols, s->paddedCols - 2 * reach);
    q->b[band * q->count + u] = sum;
  }
}

static void sum_equations(equations *q, const search *s, int reach) {
  q->refs = s->refs;
  q->bands = s->bands;
  q->window = 2 * reach + 1;
  q->count = s->refs * q->window * q->window;
  for (int j = 0; j < s->refs; ++j)
    for (int k = j; k < s->refs; ++k)
      sum_ref_products(q, s, j, k);
  for (int b = 0; b < s->bands; ++b)
    sum_band_products(q, s, b);
}

// The equations of a smaller window out of those of a large one
static void take_window(equations *q, const equations *large, int window) {
  const int places = window * window, wide = large->window;
  const int skip = (wide - window) / 2;
  int from[UNKNOWNS];
  q->refs = large->refs;
  q->bands = large->bands;
  q->window = window;
  q->count = q->refs * places;
  for (int u = 0; u < q->count; ++u)
    from[u] = u / places * wide * wide + (u % places / window + skip) * wide +
              u % places % window + skip;
  for (int u = 0; u < q->count; ++u) {
    for (int v = 0; v < q->count; ++v)
      q->a[u * q->count + v] = large->a[from[u] * large->count + from[v]];
    for (int b = 0; b < q->bands; ++b)
      q->b[b * q->count + u] = large->b[b * large->count + from[u]];
  }
}

// the weights
//
// The weight in the center of a window says nearly everything, and the ones
// around only correct it. So the centers are fitted alone, then all the weights
// may add a little to that, then those around are rounded, and at last the
// centers are fitted again for the rounded ones. A ridge, a number that is
// added to the diagonal of A, keeps the weights small when the references are
// alike.

#define CENTER_RIDGE 1e-3 // in units of the noise, like that of a form

// A way to send the weights that is worth a try. Those around the center are
// multiples of 1 << shift.
typedef struct {
  int window, shift;
  double ridge;
} form;

static const form forms[] = {{1, 0, 0}, {3, 2, .03}, {5, 1, .01}, {5, 0, .004}};

// Sets the weights in the centers, given those around them
static int fit_centers(double *weight, const equations *q, double ridge) {
  const int refs = q->refs, count = q->count, places = count / refs;
  const int center = places / 2;
  double a[WV_MAX_REFS * WV_MAX_REFS];
  double b[WV_MAX_BANDS * WV_MAX_REFS];
  for (int j = 0; j < refs; ++j) {
    const double *row = q->a + (size_t)((j * places + center) * count);
    for (int k = 0; k < refs; ++k)
      a[j * refs + k] = row[k * places + center] + (j == k ? ridge : 0);
    for (int n = 0; n < q->bands; ++n) {
      b[n * refs + j] = q->b[n * count + j * places + center];
      for (int v = 0; v < count; ++v)
        b[n * refs + j] -=
            v % places == center ? 0 : row[v] * weight[n * count + v];
    }
  }
  if (!wve_solve(a, b, refs, q->bands))
    return 0;
  for (int n = 0; n < q->bands; ++n)
    for (int j = 0; j < refs; ++j)
      weight[n * count + j * places + center] = b[n * refs + j];
  return 1;
}

// Adds to all the weights what is still missing. a of q is lost.
static int correct_all(double *weight, equations *q, double ridge) {
  const int count = q->count;
  double more[WV_MAX_BANDS * UNKNOWNS];
  for (int n = 0; n < q->bands; ++n)
    for (int u = 0; u < count; ++u) {
      double left = q->b[n * count + u];
      for (int v = 0; v < count; ++v)
        left -= q->a[u * count + v] * weight[n * count + v];
      more[n * count + u] = left;
    }
  for (int u = 0; u < count; ++u)
    q->a[u * count + u] += ridge;
  if (!wve_solve(q->a, more, count, q->bands))
    return 0;
  for (int i = 0; i < q->bands * count; ++i)
    weight[i] += more[i];
  return 1;
}

// Rounds the weights to what the header sends. Returns 0 when those of a band
// add up to more than the decoder takes.
static int round_weights(wv_tile *tile, const double *weight, int count,
                         int places, int shift) {
  for (int b = 0; b < tile->bands; ++b) {
    double size = 0;
    for (int u = 0; u < count; ++u) {
      const double v = ldexp(weight[b * count + u], WV_REF_WEIGHT_BITS);
      const int down = u % places == places / 2 ? 0 : shift;
      size += fabs(v) + (1 << down);
      if (!(size < WV_MAX_REF_WEIGHTS))
        return 0;
      tile->refWeights[b][u] =
          (int32_t)floor(ldexp(v, -down) + .5) * (1 << down);
    }
  }
  return 1;
}

// Sets the window and the weights of the tile for a form. noise is that of all
// the pixels together. Returns 0 when the form gives no weights.
static int fit_weights(wv_tile *tile, equations *q, const equations *large,
                       const form *f, double noise) {
  const int places = f->window * f->window, count = tile->refs * places;
  double weight[WV_MAX_BANDS * UNKNOWNS] = {0};
  tile->window = f->window;
  memset(tile->refWeights, 0, sizeof(tile->refWeights));
  take_window(q, large, f->window);
  if (!fit_centers(weight, q, CENTER_RIDGE * noise))
    return 0;
  if (places > 1) {
    if (!correct_all(weight, q, f->ridge * noise) ||
        !round_weights(tile, weight, count, places, f->shift))
      return 0;
    for (int u = 0; u < tile->bands * count; ++u)
      weight[u] =
          ldexp(tile->refWeights[u / count][u % count], -WV_REF_WEIGHT_BITS);
    take_window(q, large, f->window);
    if (!fit_centers(weight, q, CENTER_RIDGE * noise))
      return 0;
  }
  return round_weights(tile, weight, count, places, f->shift);
}

// the bits of what a prediction leaves

// Takes the mean from a plane, and sets 0 where the pixels do not count
static void hide_holes(float *x, const uint8_t *hasData, size_t n) {
  double sum = 0;
  size_t count = 0;
  float mean;
  for (size_t i = 0; i < n; ++i) {
    sum += hasData[i] ? x[i] : 0;
    count += hasData[i] != 0;
  }
  mean = (float)(sum / (double)count);
  for (size_t i = 0; i < n; ++i)
    x[i] = hasData[i] ? x[i] - mean : 0;
}

// A high subband, one plane for every band
typedef struct {
  int rows, cols;
  size_t plane, first; // samples of a plane, and where the first one starts
} subband;

static int list_subbands(subband *list, const search *s) {
  int n = 0;
  for (int depth = s->depths - 1; depth >= 0; --depth)
    for (size_t i = 1; i <= 3; ++i, ++n) {
      list[n].rows = s->paddedRows >> (depth + 1);
      list[n].cols = s->paddedCols >> (depth + 1);
      list[n].plane = (size_t)list[n].rows * (size_t)list[n].cols;
      list[n].first = i * (size_t)s->bands * list[n].plane;
    }
  return n;
}

// Turns the coefficients into their principal components, which go to x
static void turn_coefficients(search *s, const subband *list, int n) {
  double products[MATRIX], sum[MATRIX] = {0};
  double matrix[MATRIX], variance[WV_MAX_BANDS];
  for (int i = 0; i < n; ++i) {
    wve_gram(products, s->coef + list[i].first, list[i].plane, s->bands,
             list[i].plane);
    for (int k = 0; k < s->bands * s->bands; ++k)
      sum[k] += products[k];
  }
  wve_eigen(matrix, variance, sum, s->bands);
  for (int i = 0; i < n; ++i)
    wve_apply(s->x + list[i].first, list[i].plane, matrix, s->bands, s->bands,
              s->coef + list[i].first, list[i].plane, list[i].plane);
}

// The covariances of the subbands in x, the finest one first. The cells have 4
// x 4 coefficients but at the coarsest depth of some sizes, where they have 2 x
// 2. Returns how many are large.
static size_t fill_cells(search *s, const subband *list, int n) {
  size_t large = 0;
  s->cells.count = 0;
  for (int i = n - 1; i >= 0; --i) {
    const int side = list[i].rows % 4 == 0 && list[i].cols % 4 == 0 ? 4 : 2;
    const wve_grid grid = {list[i].rows, list[i].cols, side, side};
    s->cells.count += wve_cells_fill(
        &s->cells, s->cells.count, s->x + list[i].first, list[i].plane, &grid);
    large = side == 4 ? s->cells.count : large;
  }
  return large;
}

// Bits of the cells from first to before end with a matrix, for one coefficient
// of each
static double price_cells(search *s, const double *matrix, size_t first,
                          size_t end) {
  double sum = 0;
  for (size_t at = first; at < end; at += CHUNK) {
    const wve_cells part =
        wve_cells_part(&s->cells, at, wv_min_size(CHUNK, end - at));
    wve_energies(s->energy, CHUNK, matrix, s->bands, &part);
    for (int c = 0; c < s->bands; ++c)
      sum += wve_log_sum(s->energy + c * CHUNK, part.count, s->noise) / 2;
  }
  return sum;
}

// Bits of the bands in x with the best single matrix. x is lost.
static int price_residual(search *s, double *bits) {
  double matrix[MATRIX];
  subband list[3 * WV_MAX_DEPTHS];
  const int n = list_subbands(list, s);
  size_t large;
  int e;
  for (int b = 0; b < s->bands && s->hasData != NULL; ++b)
    hide_holes(s->x + (size_t)b * s->area, s->hasData, s->area);
  e = wve_wave97(s->coef, s->x, s->bands, s->paddedRows, s->paddedCols,
                 s->depths);
  if (e != WV_OK)
    return e;
  turn_coefficients(s, list, n);
  large = fill_cells(s, list, n);
  for (int i = 0; i < s->bands * s->bands; ++i)
    matrix[i] = i % (s->bands + 1) == 0;
  wve_cells_sample(&s->sample, &s->cells, FIT_CELLS);
  wve_log_fit(matrix, &s->sample, s->noise, 2, 3, s->fitWork);
  *bits = 16 * price_cells(s, matrix, 0, large) +
          4 * price_cells(s, matrix, large, s->cells.count);
  return WV_OK;
}

// all of it

typedef struct {
  double bits;
  int window;
  int32_t refWeights[WV_MAX_BANDS][WV_MAX_REFS * WV_MAX_WINDOW_PIXELS];
} choice;

// Prices the window and the weights that the tile has now and keeps them in
// best when they take fewer bits
static int price_weights(choice *best, search *s, const wv_tile *tile,
                         const wve_source *source, const float *signal) {
  const size_t samples = (size_t)s->bands * s->area;
  double bits, weightBits = 0;
  int e;
  if (tile->window)
    wv_predict(s->prediction, tile, source->ref, s->decoderWork);
  for (size_t i = 0; i < samples; ++i)
    s->x[i] = tile->window ? signal[i] - (float)s->prediction[i] : signal[i];
  e = price_residual(s, &bits);
  if (e == WV_OK && tile->window)
    e = wve_refs_cost(&weightBits, tile);
  if (e == WV_OK && bits + weightBits < best->bits) {
    best->bits = bits + weightBits;
    best->window = tile->window;
    memcpy(best->refWeights, tile->refWeights, sizeof(best->refWeights));
  }
  return e;
}

// No prediction and then every form whose weights fit in the equations. The
// cheapest one stays in the tile.
static int try_forms(wv_tile *tile, search *s, const wve_source *source,
                     const float *signal) {
  const int reach = 25 * tile->refs <= UNKNOWNS  ? 2
                    : 9 * tile->refs <= UNKNOWNS ? 1
                                                 : 0;
  equations *large = malloc(2 * sizeof(*large)); // and those of a form
  choice *best = malloc(sizeof(*best));
  int e = large == NULL || best == NULL ? WV_MEMORY : WV_OK;
  tile->window = 0;
  if (e == WV_OK) {
    best->bits = HUGE_VAL;
    e = keep_detail(s, source->refPixels, signal);
  }
  if (e == WV_OK) {
    sum_equations(large, s, reach);
    e = price_weights(best, s, tile, source, signal);
  }
  for (size_t i = 0; i < sizeof(forms) / sizeof(*forms) && e == WV_OK; ++i)
    if (forms[i].window / 2 <= reach &&
        fit_weights(tile, large + 1, large, &forms[i],
                    s->noise * (double)s->area))
      e = price_weights(best, s, tile, source, signal);
  if (e == WV_OK) {
    tile->window = best->window;
    memcpy(tile->refWeights, best->refWeights, sizeof(tile->refWeights));
  }
  free(large);
  free(best);
  return e;
}

int wve_choose_refs(wv_tile *tile, const wve_source *source,
                    const float *signal, double step) {
  search s = {.bands = tile->bands,
              .refs = tile->refs,
              .paddedRows = tile->paddedRows,
              .paddedCols = tile->paddedCols,
              .depths = wve_stats_depths(tile->paddedRows, tile->paddedCols),
              .area = (size_t)tile->paddedRows * (size_t)tile->paddedCols,
              .noise = NOISE_FLOOR * step * step,
              .hasData = source->hasData};
  int e = make_search(&s);
  if (e == WV_OK)
    e = try_forms(tile, &s, source, signal);
  free_search(&s);
  return e;
}
