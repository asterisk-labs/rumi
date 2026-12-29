// Chooses the filters that follow the wavelet, which decode/filter.c runs.
//
// The wavelet leaves ripples where the levels were rounded. A filter looks at
// the differences between a sample and its neighbours, and makes a small
// correction of them, which takes a part of the error away. There are two
// kinds.
//
// - The planes of depths 2 and 1, on their way back to the full size, may take
//   a constant filter of the format. wve_choose_constant_filters runs it over
//   every component and keeps it where it helps.
// - The full size, depth 0, may take taps of its own, which go in the header.
//   wve_fit_own_filters finds them by least squares. They are the same for the
//   whole component, or different for the 8 activities that a sample may have,
//   from flat ground to strong detail.
//
// The corrections are always those of the integer code of the decoder, so what
// a filter is worth here is what it will be worth there.

#include "algebra.h"
#include "encoder.h"

#include "codecs/wavelet/decode/filter.h"

#include <math.h>
#include <stdlib.h>

// The error that a filter has to take away, as a part of all of it. Less is not
// worth the time that the decoder needs.
#define LEAST_PART .0035

// the kernels of the fit

// The features of a sample stand in rows in this order. First one for each of
// the 12 pairs of neighbours, the sum of the two differences with the sample.
// Then one for each pair again, with the differences clipped. Then three for
// each of the other components that the filter looks at, the second difference
// along the rows, down the columns and along both diagonals. The error goes
// last.
#define FEATURES (WV_FILTER_TAPS + 1)
#define FEATURE_ROWS ((FEATURES + 3) & ~3) // the kernels take four at a time
#define FINE 16                            // steps of the error in a sample
#define CHUNK 256                          // samples of a row that go together
#define BIN 1024 // samples of an activity that go together
#define BIN_ROOM (BIN + 16)

// Vector code. The features are sorted by activity into bins before their
// products are summed.
typedef struct {
  void (*features)(int16_t (*v)[CHUNK], const wv_filter_plane *p, ptrdiff_t at,
                   ptrdiff_t stride, int n, const wv_filter_params *f);
  // Adds the products of the samples from..to of a bin
  void (*products)(int64_t (*sum)[FEATURE_ROWS], int16_t (*v)[BIN_ROOM],
                   int count, int from, int to);
  // Whether products keeps all its sums in 32 bits with these samples
  int (*fits)(int16_t (*v)[BIN_ROOM], int count, int from, int to);
} fit_kernels;

// No sum of products is larger than the largest sum of the squares of a
// feature. fits adds squares without their last 8 bits, which may lose 1 for
// each.
#define SQUARES_LIMIT ((1 << 23) - BIN)

// Without vectors decode/filter.c only makes planes of 32 bits, the ones that
// find_features reads.
static const fit_kernels no_kernels = {NULL, NULL, NULL};

#define VEC_FILE "codecs/wavelet/encode/filter_vec.h"
#include "codecs/wavelet/vec_each.h"
VEC_PICK(pick_fit_kernels, fit_kernels, fit_kernels_of, no_kernels)

// activities

static void map_by_rows(uint8_t *map, const wv_filter_plane *p, int rows,
                        int cols, const wv_filter_params *filter,
                        const wv_filter_kernels *kernels, uint16_t *room) {
  wv_filter_sums sums;
  wv_filter_sums_init(&sums, room, cols);
  for (int y = -4; y < rows; ++y) { // the sums need the rows before
    wv_filter_activity_row(&sums, p, y, cols, filter, kernels, room);
    if (y >= 0)
      memcpy(map + (ptrdiff_t)y * cols, sums.activity, (size_t)cols);
  }
}

static void map_by_patches(uint8_t *map, const wv_filter_plane *p, int rows,
                           int cols, const wv_filter_params *filter,
                           wv_filter_patch *patch) {
  const ptrdiff_t stride = wv_filter_stride(cols);
  for (int y = 0; y < rows; y += WV_FILTER_PATCH)
    for (int x = 0; x < cols; x += WV_FILTER_PATCH) {
      const int high = wv_min(rows - y, WV_FILTER_PATCH);
      const int wide = wv_min(cols - x, WV_FILTER_PATCH);
      wv_filter_patch_activities(patch, p->all + y * stride + x, stride, high,
                                 wide, filter);
      for (int i = 0; i < high; ++i)
        memcpy(map + (ptrdiff_t)(y + i) * cols + x,
               patch->activity + i * WV_FILTER_PATCH, (size_t)wide);
    }
}

// The vectors read over the end of the last row
static size_t activity_map_bytes(int rows, int cols) {
  return (size_t)rows * (size_t)cols + WV_ALIGN;
}

// The activity of every sample of a plane. room has wv_filter_sums_bytes.
static void map_activities(uint8_t *map, const wv_filter_plane *p, int rows,
                           int cols, const wv_filter_params *filter,
                           void *room) {
  const wv_filter_kernels *kernels = wv_pick_filter_kernels();
  if (kernels->gradients != NULL)
    map_by_rows(map, p, rows, cols, filter, kernels, room);
  else
    map_by_patches(map, p, rows, cols, filter, room);
}

// what a filter is worth

// What a component is filtered with, its own plane first
typedef struct {
  wv_filter_plane plane[1 + WV_MAX_CROSS_TAPS / 3];
  const uint8_t *map; // of activities
  ptrdiff_t mapStride;
  int rows, cols;
} filter_input;

// The squared error of a row before a correction less that after it. Where
// weight is 0 the error does not count. n is a multiple of 16, because a tile
// is padded to 64 and depth 2 has a quarter of that.
static double error_removed(const int32_t *restrict correction,
                            const int32_t *restrict samples,
                            const float *restrict target,
                            const uint8_t *restrict weight, int n) {
  float sum[16] = {0};
  double all = 0;
  for (int x = 0; x < n; x += 16)
    for (int i = 0; i < 16; ++i) {
      const float d = (float)correction[x + i];
      const float e = target[x + i] - (float)samples[x + i];
      const float counts = weight == NULL || weight[x + i] != 0 ? 1.F : 0.F;
      sum[i] += counts * d * (2 * e - d); // e^2 - (e - d)^2
    }
  for (int i = 0; i < 16; ++i)
    all += sum[i];
  return all;
}

static double squared_error(const int32_t *samples, const float *target,
                            const uint8_t *weight, size_t n) {
  double sum = 0;
  for (size_t i = 0; i < n; ++i) {
    const double d = (double)samples[i] - (double)target[i];
    sum += weight == NULL || weight[i] ? d * d : 0;
  }
  return sum;
}

// Finds what a filter adds to every sample. Returns the squared error that it
// takes away.
static double find_correction(int32_t *correction, const filter_input *in,
                              const wv_filter_params *filter,
                              const int32_t *samples, const float *target,
                              const uint8_t *weight) {
  const ptrdiff_t stride = wv_filter_stride(in->cols);
  double removed = 0;
  for (int y = 0; y < in->rows; ++y) {
    const size_t at = (size_t)y * (size_t)in->cols;
    memset(correction + at, 0, (size_t)in->cols * sizeof(*correction));
    wv_pick_filter_kernels()->apply(correction + at, in->plane, y * stride,
                                    stride, in->cols,
                                    in->map + y * in->mapStride, filter);
    removed += error_removed(correction + at, samples + at, target + at,
                             weight != NULL ? weight + at : NULL, in->cols);
  }
  return removed;
}

static void add_correction(int32_t *samples, const int32_t *correction,
                           size_t n) {
  for (size_t i = 0; i < n; ++i)
    samples[i] = wv_wrap_add(samples[i], correction[i]);
}

// the constant filters

int wve_choose_constant_filters(int32_t *samples, const float *target,
                                const uint8_t *weight, wv_tile *tile,
                                int depth) {
  filter_input in = {.rows = tile->paddedRows >> depth,
                     .cols = tile->paddedCols >> depth};
  const size_t n = (size_t)in.rows * (size_t)in.cols;
  const size_t planeBytes = wv_filter_plane_bytes(in.rows, in.cols);
  const size_t roomBytes = wv_filter_sums_bytes(in.cols);
  const size_t mapBytes = activity_map_bytes(in.rows, in.cols);
  void *block = malloc(5 * WV_ALIGN + planeBytes + roomBytes + mapBytes +
                       n * sizeof(int32_t));
  if (block == NULL)
    return WV_MEMORY;
  wv_arena arena = {.base = wv_aligned(block)};
  void *plane = wv_arena_take(&arena, planeBytes);
  void *room = wv_arena_take(&arena, roomBytes);
  uint8_t *map = wv_arena_take(&arena, mapBytes);
  int32_t *correction = wv_arena_take(&arena, n * sizeof(*correction));
  in.map = map;
  in.mapStride = in.cols;
  for (int c = 0; c < tile->components; ++c, samples += n, target += n) {
    wv_filter_params filter;
    wv_filter_params_of(&filter, tile, depth, c);
    wv_filter_plane_make(&in.plane[0], plane, samples, in.rows, in.cols,
                         filter.shift);
    map_activities(map, &in.plane[0], in.rows, in.cols, &filter, room);
    tile->filterKind[depth][c] =
        find_correction(correction, &in, &filter, samples, target, weight) >
        LEAST_PART * squared_error(samples, target, weight, n);
    if (tile->filterKind[depth][c])
      add_correction(samples, correction, n);
  }
  free(block);
  return WV_OK;
}

// the products of the features
//
// The taps w with the least squared error solve A w = b, where A has the sums
// over the samples of the products of two features, and b those of a feature
// and the error. The error is one more feature here, so one table has both, and
// there is a table for every activity.

typedef struct {
  int count; // of features, the error with them
  int64_t sum[WV_ACTIVITIES][FEATURE_ROWS][FEATURE_ROWS]; // for j >= i only
  // The samples of an activity that wait to be summed
  int held[WV_ACTIVITIES];
  int16_t bin[WV_ACTIVITIES][FEATURE_ROWS][BIN_ROOM];
  int16_t chunk[FEATURE_ROWS][CHUNK]; // features before they are sorted
} products;

// To 16 bits without -32768, so that two products fit in 32 bits
static int32_t clamp16(int32_t v) {
  return v < -INT16_MAX ? -INT16_MAX : v > INT16_MAX ? INT16_MAX : v;
}

// The features of a sample, all but the error
static void find_features(int32_t *v, const filter_input *in, ptrdiff_t at,
                          const wv_filter_params *filter) {
  const ptrdiff_t stride = wv_filter_stride(in->cols);
  const int32_t *p = in->plane[0].all + at;
  for (int i = 0; i < WV_FILTER_PAIRS; ++i) {
    const int32_t a =
        wv_saturate16(wv_wrap_sub(p[filter->pairOffset[i]], p[0]));
    const int32_t b =
        wv_saturate16(wv_wrap_sub(p[-filter->pairOffset[i]], p[0]));
    v[i] = clamp16(a + b);
    v[WV_FILTER_PAIRS + i] = wv_clip(a, filter->tau) + wv_clip(b, filter->tau);
  }
  v += 2 * WV_FILTER_PAIRS;
  for (int j = 1; j <= filter->crossPlanes; ++j, v += 3) {
    p = in->plane[j].all + at;
    v[0] = clamp16(wv_second_difference(p, 1));
    v[1] = clamp16(wv_second_difference(p, stride));
    v[2] = clamp16(wv_wrap_add(wv_second_difference(p, stride + 1),
                               wv_second_difference(p, stride - 1)));
  }
}

static void add_row_plain(products *t, const filter_input *in, int y,
                          const int16_t *error,
                          const wv_filter_params *filter) {
  const uint8_t *activity = in->map + y * in->mapStride;
  for (int x = 0; x < in->cols; ++x) {
    int64_t(*sum)[FEATURE_ROWS] = t->sum[activity[x]];
    int32_t v[FEATURES];
    find_features(v, in, y * wv_filter_stride(in->cols) + x, filter);
    v[t->count - 1] = error[x];
    for (int i = 0; i < t->count; ++i)
      for (int j = i; j < t->count; ++j)
        sum[i][j] += v[i] * v[j];
  }
}

// Sums a part of a bin, in halves when 32 bits are too few for all of it
static void sum_part(products *t, int activity, const fit_kernels *k, int from,
                     int to) {
  const int middle = ((from + to) / 2 + 15) & ~15;
  if (to - from <= 16 || k->fits(t->bin[activity], t->count, from, to)) {
    k->products(t->sum[activity], t->bin[activity], t->count, from, to);
    return;
  }
  sum_part(t, activity, k, from, middle);
  sum_part(t, activity, k, middle, to);
}

// Sums the bins that hold more than most samples. Zeros complete the last
// vector.
static void empty_bins(products *t, int most, const fit_kernels *k) {
  for (int a = 0; a < WV_ACTIVITIES; ++a) {
    const int n = t->held[a];
    if (n <= most)
      continue;
    for (int i = 0; i < t->count; ++i)
      memset(t->bin[a][i] + n, 0, 16 * sizeof(int16_t));
    sum_part(t, a, k, 0, (n + 15) & ~15);
    t->held[a] = 0;
  }
}

static void add_row(products *t, const filter_input *in, int y,
                    const int16_t *error, const wv_filter_params *filter,
                    const fit_kernels *k) {
  const ptrdiff_t stride = wv_filter_stride(in->cols);
  for (int from = 0; from < in->cols; from += CHUNK) {
    const uint8_t *activity = in->map + y * in->mapStride + from;
    const int n = wv_min(in->cols - from, CHUNK);
    int to[CHUNK]; // place of every sample in its bin
    k->features(t->chunk, in->plane, y * stride + from, stride, n, filter);
    memcpy(t->chunk[t->count - 1], error + from, (size_t)n * sizeof(*error));
    empty_bins(t, BIN - CHUNK, k);
    for (int x = 0; x < n; ++x)
      to[x] = t->held[activity[x]]++;
    for (int i = 0; i < t->count; ++i)
      for (int x = 0; x < n; ++x)
        t->bin[activity[x]][i][to[x]] = t->chunk[i][x];
  }
}

// The error of a row, in 1 / FINE of a sample as the filter reads it
static void find_errors(int16_t *restrict error, const float *restrict target,
                        const int32_t *restrict samples, float scale, int n) {
  for (int x = 0; x < n; ++x) {
    float e = (target[x] - (float)samples[x]) * scale;
    e = e < -32767.F ? -32767.F : e > 32767.F ? 32767.F : e;
    error[x] = (int16_t)(e < 0 ? e - .5F : e + .5F);
  }
}

static void sum_products(products *t, const filter_input *in,
                         const int32_t *samples, const float *target,
                         const wv_filter_params *filter, int16_t *error) {
  const fit_kernels *k = pick_fit_kernels();
  const float scale = (float)FINE / (float)(1 << filter->shift);
  memset(t->sum, 0, sizeof(t->sum));
  memset(t->held, 0, sizeof(t->held));
  for (int y = 0; y < in->rows; ++y) {
    const size_t at = (size_t)y * (size_t)in->cols;
    find_errors(error, target + at, samples + at, scale, in->cols);
    if (k->features != NULL)
      add_row(t, in, y, error, filter, k);
    else
      add_row_plain(t, in, y, error, filter);
  }
  empty_bins(t, 0, k);
}

// the taps

// The squared error that some taps take away, 2 w b - w A w. n features, and
// the error after them.
static double expected_gain(const int8_t *taps, int64_t (*sum)[FEATURE_ROWS],
                            int n) {
  double gain = 0;
  for (int i = 0; i < n; ++i) {
    double part =
        2. / FINE * (double)sum[i][n] - taps[i] / 256. * (double)sum[i][i];
    for (int j = i + 1; j < n; ++j)
      part -= taps[j] / 128. * (double)sum[i][j];
    gain += taps[i] / 256. * part;
  }
  return gain;
}

// Finds the taps for a table of products, in 1/256. Returns the bits that they
// take, or 0 without taps when those are worth less than their bits. price is
// that of a bit, in squared error.
static double solve_taps(int8_t *taps, int64_t (*sum)[FEATURE_ROWS], int n,
                         double price) {
  double a[WV_FILTER_TAPS * WV_FILTER_TAPS], b[WV_FILTER_TAPS], trace = 0;
  int32_t sent[WV_FILTER_TAPS];
  memset(taps, 0, WV_FILTER_TAPS);
  if (sum[0][0] == 0)
    return 0;
  for (int i = 0; i < n; ++i)
    trace += (double)sum[i][i];
  for (int i = 0; i < n; ++i) {
    b[i] = (double)sum[i][n] / FINE;
    for (int j = 0; j <= i; ++j)
      a[i * n + j] = (double)sum[j][i];
    a[i * n + i] += 1e-3 * trace / n + 1e-9; // keeps the taps small
  }
  if (!wve_solve(a, b, n, 1))
    return 0;
  for (int i = 0; i < n; ++i) {
    const double v = rint(b[i] * 256);
    taps[i] = (int8_t)(v < -127 ? -127 : v > 127 ? 127 : v);
    sent[i] = taps[i];
  }
  const double bits = wve_vector_cost(sent, n);
  if (expected_gain(taps, sum, n) > price * bits)
    return bits;
  memset(taps, 0, WV_FILTER_TAPS);
  return 0;
}

typedef struct {
  int kind; // WV_FILTER_ONE or WV_FILTER_BY_ACTIVITY
  int8_t taps[WV_ACTIVITIES][WV_FILTER_TAPS];
  double bits; // 0 for a filter without taps
} candidate;

// Finds the taps for every activity, and those for all the samples from the sum
// of the tables. The tables are lost.
static void solve_candidates(candidate *byActivity, candidate *one, products *t,
                             double price) {
  const int n = t->count - 1;
  byActivity->kind = WV_FILTER_BY_ACTIVITY;
  byActivity->bits = 0;
  for (int a = 0; a < WV_ACTIVITIES; ++a)
    byActivity->bits += solve_taps(byActivity->taps[a], t->sum[a], n, price);
  for (int a = 1; a < WV_ACTIVITIES; ++a)
    for (int i = 0; i < FEATURE_ROWS; ++i)
      for (int j = 0; j < FEATURE_ROWS; ++j)
        t->sum[0][i][j] += t->sum[a][i][j];
  one->kind = WV_FILTER_ONE;
  one->bits = solve_taps(one->taps[0], t->sum[0], n, price);
}

// the filters of the full size

typedef struct {
  double price; // of a bit, in squares of a sample
  wv_filter_sources sources;
  uint8_t *planes;        // of the sources, and one more
  uint8_t *map, *noMap;   // of the activities, and a row where all are 0
  void *room;             // of map_activities
  int32_t *correction[2]; // of the best candidate and of the one being tried
  int16_t *error;
  products *products;
} fitting;

static void set_filter(wv_tile *tile, int c, const candidate *k) {
  tile->filterKind[0][c] = (uint8_t)k->kind;
  memcpy(tile->filterTaps[c], k->taps,
         (size_t)wv_filter_activities(k->kind) * WV_FILTER_TAPS);
}

// Leaves the correction of a candidate in correction[1]. Returns the squared
// error that it takes away.
static double try_candidate(const candidate *k, int c, wv_tile *tile,
                            filter_input *in, const int32_t *samples,
                            const float *target, fitting *f) {
  const int byActivity = k->kind == WV_FILTER_BY_ACTIVITY;
  wv_filter_params filter;
  set_filter(tile, c, k);
  wv_filter_params_of(&filter, tile, 0, c);
  in->map = byActivity ? f->map : f->noMap;
  in->mapStride = byActivity ? tile->paddedCols : 0;
  return find_correction(f->correction[1], in, &filter, samples, target, NULL);
}

// Fits the filters of component c and runs the better one, if any is worth its
// bits and its time. The one with activities takes longer in the decoder, so
// more is asked of it.
static void fit_component(int32_t *samples, const float *target, wv_tile *tile,
                          int c, fitting *f) {
  filter_input in = {.map = f->map,
                     .mapStride = tile->paddedCols,
                     .rows = tile->paddedRows,
                     .cols = tile->paddedCols};
  const size_t n = (size_t)in.rows * (size_t)in.cols;
  const double least = LEAST_PART * squared_error(samples, target, NULL, n);
  const double asked[2] = {least * 1, least * 1.5};
  candidate k[2]; // one filter, and one for every activity
  const candidate *best = NULL;
  double bestGain = 0;
  wv_filter_params filter;
  tile->filterKind[0][c] = WV_FILTER_BY_ACTIVITY; // for its parameters
  wv_filter_params_of(&filter, tile, 0, c);
  wv_filter_planes_of(in.plane, samples, tile, c, &f->sources,
                      f->planes + 4 * wv_filter_plane_bytes(in.rows, in.cols));
  map_activities(f->map, &in.plane[0], in.rows, in.cols, &filter, f->room);
  sum_products(f->products, &in, samples, target, &filter, f->error);
  // the products are of samples that lost shift bits
  solve_candidates(&k[1], &k[0], f->products,
                   f->price / (1 << 2 * filter.shift));
  for (int i = 0; i < 2; ++i) {
    if (k[i].bits == 0)
      continue;
    const double gain = try_candidate(&k[i], c, tile, &in, samples, target, f) -
                        f->price * k[i].bits - asked[i];
    if (gain > bestGain) {
      int32_t *swap = f->correction[0];
      f->correction[0] = f->correction[1];
      f->correction[1] = swap;
      bestGain = gain;
      best = &k[i];
    }
  }
  memset(tile->filterTaps[c], 0, sizeof(tile->filterTaps[c]));
  tile->filterKind[0][c] = WV_FILTER_NONE;
  if (best == NULL)
    return;
  set_filter(tile, c, best);
  add_correction(samples, f->correction[0], n);
}

static void take_arrays(fitting *f, wv_arena *a, const wv_tile *tile) {
  const size_t cols = (size_t)tile->paddedCols;
  const size_t n = (size_t)tile->paddedRows * cols;
  f->planes = wv_arena_take(
      a, 5 * wv_filter_plane_bytes(tile->paddedRows, tile->paddedCols));
  f->room = wv_arena_take(a, wv_filter_sums_bytes(tile->paddedCols));
  f->map =
      wv_arena_take(a, activity_map_bytes(tile->paddedRows, tile->paddedCols));
  f->noMap = wv_arena_take(a, cols + WV_ALIGN);
  f->correction[0] = wv_arena_take(a, n * sizeof(int32_t));
  f->correction[1] = wv_arena_take(a, n * sizeof(int32_t));
  f->error = wv_arena_take(a, cols * sizeof(*f->error));
  f->products = wv_arena_take(a, sizeof(*f->products));
}

int wve_fit_own_filters(int32_t *samples, const float *target, wv_tile *tile,
                        double halfStep) {
  const size_t cols = (size_t)tile->paddedCols;
  const size_t n = (size_t)tile->paddedRows * cols;
  fitting f = {.price = WVE_BIT_PRICE * halfStep * halfStep};
  wv_arena arena = {0};
  int withLevels = 0, some = 0;
  void *block;
  take_arrays(&f, &arena, tile); // only counts
  block = malloc(arena.used + WV_ALIGN);
  if (block == NULL)
    return WV_MEMORY;
  arena = (wv_arena){.base = wv_aligned(block)};
  take_arrays(&f, &arena, tile);
  memset(f.noMap, 0, cols + WV_ALIGN);
  memset(f.products->bin, 0, sizeof(f.products->bin));
  memset(tile->filterKind[0], 0, sizeof(tile->filterKind[0]));
  memset(tile->filterTaps, 0, sizeof(tile->filterTaps));
  for (int c = 0; c < tile->components; ++c)
    withLevels += wv_has_levels(tile, c);
  tile->crossPlanes = withLevels > 0 ? wv_min(withLevels - 1, 3) : 0;
  f.products->count = 2 * WV_FILTER_PAIRS + 3 * tile->crossPlanes + 1;
  wv_filter_sources_make(&f.sources, samples, tile, f.planes);
  for (int c = 0; c < tile->components; ++c) {
    if (wv_has_levels(tile, c))
      fit_component(samples + (size_t)c * n, target + (size_t)c * n, tile, c,
                    &f);
    some |= tile->filterKind[0][c];
  }
  tile->crossPlanes = some ? tile->crossPlanes : 0;
  free(block);
  return WV_OK;
}
