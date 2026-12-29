// Runs the filters of a depth over the components. filter.h says what a filter
// is. wv_filter, at the end, takes these steps for every component that has
// one.
//
//   1. The samples are rounded and mirrored at the borders, into a plane that
//      the filter reads while it writes the samples.
//   2. The activity of every sample is found, when there are taps for each.
//   3. The taps are applied.
//
// With vectors steps 2 and 3 go row by row, else they go by patches.

#include "filter.h"
#include "tables.h"

#include <string.h>

// By depth, the bits that the samples lose. Then the most that a clipped
// difference counts and the limits of the activities, both as constants for
// scale_constant(), because they grow with the step of the quantizer.
static const uint8_t lost_bits[3] = {3, 2, 1};
static const uint32_t tau_constant[3] = {1048576, 1084898, 988272};
static const uint32_t limit_constant[3][7] = {
    {7699183, 19920874, 39321600, 70118332, 119005097, 196608000, 319794929},
    {7965881, 20610929, 40683692, 72547216, 123127408, 203418458, 330872556},
    {7256397, 18775210, 37060184, 66085773, 112161022, 185300922, 301403276}};

static int32_t scale_constant(const wv_tile *tile, uint32_t constant) {
  return (int32_t)((wv_step_times(tile, constant) + ((uint64_t)1 << 45)) >> 46);
}

// one sample at a time, exact for everything

// How much the samples change at p, half of their second difference
static int32_t find_gradient(const int32_t *p, ptrdiff_t step) {
  const uint32_t half = (wv_abs(wv_second_difference(p, step)) + 1) >> 1;
  return (int32_t)wv_min_u32(half, WV_GRADIENT_MAX);
}

// Adds up the gradients of one direction over 5 x 5 samples, first along the
// rows and then down the columns
static void sum_gradients(uint16_t *sum, uint16_t *rowSums,
                          const int32_t *samples, ptrdiff_t stride,
                          ptrdiff_t step, int rows, int cols) {
  enum { ROW = WV_FILTER_PATCH };
  uint16_t line[ROW + 4];
  for (int y = 0; y < rows + 4; ++y) {
    const int32_t *from = samples + (y - 2) * stride - 2;
    uint16_t *to = rowSums + y * ROW;
    for (int x = 0; x < cols + 4; ++x)
      line[x] = (uint16_t)find_gradient(from + x, step);
    for (int x = 0; x < cols; ++x)
      to[x] = (uint16_t)(line[x] + line[x + 1] + line[x + 2] + line[x + 3] +
                         line[x + 4]);
  }
  for (int y = 0; y < rows; ++y, rowSums += ROW)
    for (int x = 0; x < cols; ++x)
      sum[y * ROW + x] =
          (uint16_t)(rowSums[x] + rowSums[ROW + x] + rowSums[2 * ROW + x] +
                     rowSums[3 * ROW + x] + rowSums[4 * ROW + x]);
}

void wv_filter_patch_activities(wv_filter_patch *patch, const int32_t *samples,
                                ptrdiff_t stride, int rows, int cols,
                                const wv_filter_params *filter) {
  sum_gradients(patch->sum[0], patch->rowSums, samples, stride, 1, rows, cols);
  sum_gradients(patch->sum[1], patch->rowSums, samples, stride, stride, rows,
                cols);
  for (int y = 0; y < rows; ++y)
    for (int x = 0; x < cols; ++x) {
      const int at = y * WV_FILTER_PATCH + x;
      int activity = 0;
      for (int i = 0; i < 7; ++i)
        activity += patch->sum[0][at] + patch->sum[1][at] >= filter->limits[i];
      patch->activity[at] = (uint8_t)activity;
    }
}

// The taps of the 12 pairs for the sample at p
static int32_t sum_own_taps(const int32_t *p, const wv_filter_params *filter,
                            int activity) {
  int32_t sum = 0;
  for (int i = 0; i < WV_FILTER_PAIRS; ++i) {
    const int32_t a =
        wv_saturate16(wv_wrap_sub(p[filter->pairOffset[i]], p[0]));
    const int32_t b =
        wv_saturate16(wv_wrap_sub(p[-filter->pairOffset[i]], p[0]));
    sum += filter->tap[i][activity] * wv_saturate16(a + b);
    sum += filter->tap[WV_FILTER_PAIRS + i][activity] *
           (wv_clip(a, filter->tau) + wv_clip(b, filter->tau));
  }
  return sum;
}

// The taps of the other components, which begin at planes[1], for sample at of
// all of them
static int32_t sum_cross_taps(const int32_t *const *planes, ptrdiff_t at,
                              ptrdiff_t stride, const wv_filter_params *filter,
                              int activity) {
  int32_t sum = 0;
  for (int i = 2 * WV_FILTER_PAIRS; i < filter->tapCount; ++i) {
    const int32_t *p = planes[1 + filter->feature[i] / 3] + at;
    const int direction = filter->feature[i] % 3;
    const int32_t v = direction == 2
                          ? wv_wrap_add(wv_second_difference(p, stride + 1),
                                        wv_second_difference(p, stride - 1))
                          : wv_second_difference(p, direction ? stride : 1);
    sum += filter->tap[i][activity] * wv_saturate16(v);
  }
  return sum;
}

static void apply_plain(int32_t *samples, const wv_filter_plane *plane,
                        ptrdiff_t at, ptrdiff_t stride, int cols,
                        const uint8_t *activity,
                        const wv_filter_params *filter) {
  const int32_t *row[1 + WV_MAX_CROSS_TAPS / 3] = {NULL};
  for (int i = 0; i <= filter->crossPlanes; ++i)
    row[i] = plane[i].all + at;
  for (int x = 0; x < cols; ++x) {
    const int32_t sum = (128 >> filter->shift) +
                        sum_own_taps(row[0] + x, filter, activity[x]) +
                        sum_cross_taps(row, x, stride, filter, activity[x]);
    samples[x] = wv_wrap_add(samples[x], sum >> (8 - filter->shift));
  }
}

// The plain way finds the activities by patches, so it has no kernels for them.
static const wv_filter_kernels plain = {NULL, NULL, NULL, apply_plain};

#define VEC_FILE "codecs/wavelet/decode/filter_vec.h"
#include "codecs/wavelet/vec_each.h"
VEC_PICK(pick, wv_filter_kernels, path, plain)

const wv_filter_kernels *wv_pick_filter_kernels(void) { return pick(); }

// the taps of a component

// Takes tap i of every activity. Those of other components are left out when no
// activity has them.
static void add_tap(wv_filter_params *filter, const int8_t *taps, int stride,
                    int i) {
  int any = i < 2 * WV_FILTER_PAIRS;
  for (int a = 0; a < filter->activities; ++a)
    any |= taps[a * stride + i];
  if (!any)
    return;
  for (int a = 0; a < filter->activities; ++a) {
    const int8_t tap = taps[a * stride + i];
    filter->tap[filter->tapCount][a] = tap;
    filter->tapRow[a][filter->tapCount] = tap;
    filter->used[a] |= tap != 0 ? 255 : 0;
  }
  filter->feature[filter->tapCount++] = (int8_t)(i - 2 * WV_FILTER_PAIRS);
}

void wv_filter_limits(int32_t limits[8], const wv_tile *tile, int depth) {
  for (int i = 0; i < 7; ++i)
    limits[i] = scale_constant(tile, limit_constant[depth][i]);
  limits[7] = scale_constant(tile, tau_constant[depth]);
}

// Depth 0 has the taps of the tile. The others have fitted ones, for the first
// component, for the second one and for all that follow.
void wv_filter_params_of(wv_filter_params *filter, const wv_tile *tile,
                         int depth, int component) {
  const ptrdiff_t stride = wv_filter_stride(tile->paddedCols >> depth);
  const int8_t *taps = depth == 0
                           ? tile->filterTaps[component][0]
                           : wvt_filter[depth - 1][wv_min(component, 2)][0];
  const int tapStride = depth == 0 ? WV_FILTER_TAPS : 2 * WV_FILTER_PAIRS;
  int32_t limits[8];
  wv_filter_limits(limits, tile, depth);
  memset(filter, 0, sizeof(*filter));
  filter->activities =
      depth == 0 ? wv_filter_activities(tile->filterKind[0][component])
                 : WV_ACTIVITIES;
  filter->crossPlanes = depth == 0 ? tile->crossPlanes : 0;
  filter->shift = lost_bits[depth];
  filter->tau = limits[7];
  memcpy(filter->limits, limits, sizeof(filter->limits));
  for (int i = 0; i < WV_FILTER_PAIRS; ++i)
    filter->pairOffset[i] = wv_pair_y[i] * stride + wv_pair_x[i];
  for (int i = 0; i < 2 * WV_FILTER_PAIRS + 3 * filter->crossPlanes; ++i)
    add_tap(filter, taps, tapStride, i);
}

// the planes that a filter reads

size_t wv_filter_plane_bytes(int rows, int cols) {
  return WV_ROUND_UP(((size_t)rows + 2 * WV_FILTER_REACH) *
                     (size_t)wv_filter_stride(cols) * sizeof(int32_t));
}

// Writes the samples beyond every border. They mirror the inner ones without
// repeating the border. size is the bytes of a sample.
static void mirror_borders(uint8_t *plane, int rows, int cols, size_t size) {
  const ptrdiff_t stride = wv_filter_stride(cols) * (ptrdiff_t)size;
  const size_t left = WV_FILTER_REACH * size;
  const size_t bytes = ((size_t)cols + 2 * WV_FILTER_REACH) * size;
  for (int y = 0; y < rows; ++y)
    for (int i = 1; i <= WV_FILTER_REACH; ++i) {
      uint8_t *row = plane + y * stride;
      memcpy(row - (size_t)i * size, row + (size_t)i * size, size);
      memcpy(row + (size_t)(cols - 1 + i) * size,
             row + (size_t)(cols - 1 - i) * size, size);
    }
  for (int i = 1; i <= WV_FILTER_REACH; ++i) {
    memcpy(plane - i * stride - left, plane + i * stride - left, bytes);
    memcpy(plane + (rows - 1 + i) * stride - left,
           plane + (rows - 1 - i) * stride - left, bytes);
  }
}

static void round_samples(int32_t *plane, const int32_t *samples, int rows,
                          int cols, int shift) {
  const int32_t half = 1 << (shift - 1);
  for (int y = 0; y < rows; ++y, samples += cols)
    for (int x = 0; x < cols; ++x)
      plane[y * wv_filter_stride(cols) + x] =
          wv_wrap_add(samples[x], half) >> shift;
}

// Rounds to 16 bits first. Only then the range is known, and when it is too
// large the samples are rounded again to 32 bits. Rounding must not wrap in the
// 16 bits, because then the range would be wrong.
void wv_filter_plane_make(wv_filter_plane *plane, void *buffer,
                          const int32_t *samples, int rows, int cols,
                          int shift) {
  const wv_filter_kernels *kernels = pick();
  const ptrdiff_t first =
      WV_FILTER_REACH * wv_filter_stride(cols) + WV_FILTER_EDGE;
  int16_t *low = (int16_t *)buffer + first;
  int32_t *all = (int32_t *)buffer + first;
  *plane = (wv_filter_plane){low, all, WV_WIDE, INT32_MAX};
  if (kernels->round != NULL) {
    int32_t range[2];
    kernels->round(low, samples, rows, cols, shift, range);
    const int64_t width = ((int64_t)range[1] - range[0]) >> shift;
    if (width < WV_SHORT_RANGE && range[1] <= INT32_MAX - (1 << shift)) {
      plane->kind = width < WV_CALM_RANGE ? WV_CALM : WV_SHORT;
      plane->range = (int32_t)width;
      mirror_borders((uint8_t *)low, rows, cols, sizeof(*low));
      return;
    }
  }
  round_samples(all, samples, rows, cols, shift);
  mirror_borders((uint8_t *)all, rows, cols, sizeof(*all));
}

void wv_filter_sources_make(wv_filter_sources *sources, const int32_t *samples,
                            const wv_tile *tile, uint8_t *work) {
  const int rows = tile->paddedRows, cols = tile->paddedCols;
  const size_t n = (size_t)rows * (size_t)cols;
  sources->count = 0;
  if (tile->crossPlanes == 0)
    return;
  for (int c = 0; c < tile->components && sources->count <= tile->crossPlanes;
       ++c) {
    if (!wv_has_levels(tile, c))
      continue;
    sources->component[sources->count] = c;
    wv_filter_plane_make(&sources->plane[sources->count],
                         work + (size_t)sources->count *
                                    wv_filter_plane_bytes(rows, cols),
                         samples + (size_t)c * n, rows, cols, lost_bits[0]);
    ++sources->count;
  }
}

void wv_filter_planes_of(wv_filter_plane *planes, const int32_t *samples,
                         const wv_tile *tile, int component,
                         const wv_filter_sources *sources, void *buffer) {
  int others = 0, own = 0;
  for (int i = 0; i < sources->count; ++i)
    if (sources->component[i] == component) {
      planes[0] = sources->plane[i];
      own = 1;
    } else if (others < tile->crossPlanes) {
      planes[1 + others++] = sources->plane[i];
    }
  if (!own)
    wv_filter_plane_make(&planes[0], buffer, samples, tile->paddedRows,
                         tile->paddedCols, lost_bits[0]);
}

// a component

// The sums of both directions take six rows each, a ring of five and the sum,
// and the activities take one more.
enum { RING = 5, SUM_ROWS = RING + 1 };
static size_t count_sums_bytes(int cols) {
  return WV_ROUND_UP((2 * SUM_ROWS + 1) * (size_t)wv_filter_stride(cols) *
                     sizeof(uint16_t));
}

size_t wv_filter_sums_bytes(int cols) {
  return wv_max_size(count_sums_bytes(cols),
                     WV_ROUND_UP(sizeof(wv_filter_patch)));
}

void wv_filter_sums_init(wv_filter_sums *sums, uint16_t *space, int cols) {
  const ptrdiff_t stride = wv_filter_stride(cols);
  memset(space, 0, count_sums_bytes(cols));
  sums->activity = (uint8_t *)(space + 2 * SUM_ROWS * stride);
  for (int i = 0; i < 2; ++i)
    sums->sum[i] = space + (SUM_ROWS * i + RING) * stride + WV_FILTER_EDGE;
}

void wv_filter_activity_row(wv_filter_sums *sums, const wv_filter_plane *plane,
                            int y, int cols, const wv_filter_params *filter,
                            const wv_filter_kernels *kernels, uint16_t *space) {
  const ptrdiff_t stride = wv_filter_stride(cols);
  const int slot = (y + RING) % RING; // y is at least -4
  for (int i = 0; i < 2; ++i)
    sums->ring[i] = space + (SUM_ROWS * i + slot) * stride + WV_FILTER_EDGE;
  kernels->gradients(sums, plane, (y + 2) * stride, stride, cols);
  if (y >= 0)
    kernels->activities(sums, cols, filter);
}

static void filter_rows(int32_t *samples, const wv_filter_plane *planes,
                        int rows, int cols, const wv_filter_params *filter,
                        const wv_filter_kernels *kernels, uint16_t *space) {
  const ptrdiff_t stride = wv_filter_stride(cols);
  const int hasActivities = filter->activities > 1;
  wv_filter_sums sums;
  wv_filter_sums_init(&sums, space, cols); // all the activities are 0
  for (int y = hasActivities ? -4 : 0; y < rows; ++y) {
    if (hasActivities)
      wv_filter_activity_row(&sums, planes, y, cols, filter, kernels, space);
    if (y >= 0)
      kernels->apply(samples + (ptrdiff_t)y * cols, planes, y * stride, stride,
                     cols, sums.activity, filter);
  }
}

static void filter_patches(int32_t *samples, const wv_filter_plane *planes,
                           int rows, int cols, const wv_filter_params *filter,
                           wv_filter_patch *patch) {
  enum { SIDE = WV_FILTER_PATCH };
  const ptrdiff_t stride = wv_filter_stride(cols);
  memset(patch->activity, 0, sizeof(patch->activity));
  for (int y = 0; y < rows; y += SIDE)
    for (int x = 0; x < cols; x += SIDE) {
      const int height = wv_min(rows - y, SIDE), width = wv_min(cols - x, SIDE);
      if (filter->activities > 1)
        wv_filter_patch_activities(patch, planes->all + y * stride + x, stride,
                                   height, width, filter);
      for (int i = 0; i < height; ++i)
        apply_plain(samples + (ptrdiff_t)(y + i) * cols + x, planes,
                    (y + i) * stride + x, stride, width,
                    patch->activity + i * SIDE, filter);
    }
}

// Room for the four planes that depth 0 may share, for the one of a component,
// and for its sums
size_t wv_filter_work(const wv_tile *tile) {
  return 5 * wv_filter_plane_bytes(tile->paddedRows, tile->paddedCols) +
         wv_filter_sums_bytes(tile->paddedCols);
}

void wv_filter(int32_t *samples, const wv_tile *tile, int depth, void *work) {
  const int rows = tile->paddedRows >> depth, cols = tile->paddedCols >> depth;
  const wv_filter_kernels *kernels = pick();
  uint8_t *const own =
      (uint8_t *)work +
      4 * wv_filter_plane_bytes(tile->paddedRows, tile->paddedCols);
  void *const space = own + wv_filter_plane_bytes(rows, cols);
  wv_filter_sources sources = {.count = 0};
  if (depth == 0)
    wv_filter_sources_make(&sources, samples, tile, work);
  for (int c = 0; c < tile->components;
       ++c, samples += (size_t)rows * (size_t)cols) {
    wv_filter_plane planes[1 + WV_MAX_CROSS_TAPS / 3];
    wv_filter_params filter;
    if (tile->filterKind[depth][c] == WV_FILTER_NONE)
      continue;
    wv_filter_params_of(&filter, tile, depth, c);
    if (depth == 0)
      wv_filter_planes_of(planes, samples, tile, c, &sources, own);
    else
      wv_filter_plane_make(&planes[0], own, samples, rows, cols, filter.shift);
    if (kernels->gradients != NULL)
      filter_rows(samples, planes, rows, cols, &filter, kernels, space);
    else
      filter_patches(samples, planes, rows, cols, &filter, space);
  }
}
