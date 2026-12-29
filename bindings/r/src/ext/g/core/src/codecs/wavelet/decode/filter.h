// The filters that go over the samples after the wavelet, at depths 0 to 2, and
// what the encoder needs of them to choose their taps.
//
// A filter adds to every sample a weighted sum of what is around it. For the
// component itself it has 12 pairs of samples, the two of a pair on opposite
// sides of the middle one and up to 3 samples away. A pair gives two numbers,
// both with a tap. One is the sum of the differences of the two samples to the
// middle one. The other is the same sum when each difference counts at most
// tau, so an edge does not reach the sample. At depth 0 a filter may also look
// at up to three other components. Each of them gives its second differences
// along the row, along the column and along both diagonals together.
//
// A filter has one set of taps for all the samples, or one for each of eight
// activities. The activity of a sample says how much the 5 x 5 samples around
// it change.

#ifndef GEOZL_WAVELET_DECODE_FILTER_H
#define GEOZL_WAVELET_DECODE_FILTER_H

#include "synth.h"

#define WV_FILTER_REACH 3   // samples that a filter looks away from the middle
#define WV_FILTER_EDGE 32   // samples kept free beside a row for the vectors
#define WV_FILTER_PAIRS 12  // the taps of tile.h have two for each of them
#define WV_MAX_CROSS_TAPS 9 // three for each of three other components
#define WV_ACTIVITIES 8
// A change along a row or a column counts at most this, so 25 of them fit in 15
// bits.
#define WV_GRADIENT_MAX 1310
// The taps of a filter up to whole blocks of eight
#define WV_FILTER_TAP_ROW ((WV_FILTER_TAPS + 7) & ~7)
// The plain way finds the activities in patches of this side.
#define WV_FILTER_PATCH 64

// Where the first sample of a pair is. The second one is at the opposite side.
static const int8_t wv_pair_y[WV_FILTER_PAIRS] = {0, 0, 0, 1, 2, 3,
                                                  1, 1, 1, 1, 2, 2};
static const int8_t wv_pair_x[WV_FILTER_PAIRS] = {1, 2,  3, 0,  0, 0,
                                                  1, -1, 2, -2, 1, -1};

// A filter reads rounded samples, with 1 to 3 bits less. It only looks at how
// far they are from each other, so their low 16 bits are enough when the
// samples of a plane are close. That depends on the largest sample less the
// smallest one.
#define WV_CALM_RANGE 8191   // under this four differences fit in 16 bits
#define WV_SHORT_RANGE 32512 // under this one of them does
enum {
  WV_CALM,
  WV_SHORT,
  WV_WIDE // 32 bits
};

// The rounded samples of a component, with WV_FILTER_REACH mirrored ones beyond
// each border. A row takes wv_filter_stride() samples.
typedef struct {
  const int16_t *low; // the first sample, for WV_CALM and WV_SHORT
  const int32_t *all; // the first sample, for WV_WIDE
  int kind;
  int32_t range; // the largest less the smallest, not for WV_WIDE
} wv_filter_plane;

// The filter of a component, ready to run. The first 24 taps are for the pairs,
// first the 12 of the whole differences and then those of the clipped ones. The
// others are for other components, and only those that some activity has.
typedef struct {
  int activities;    // sets of taps, 1 or 8
  int crossPlanes;   // other components, 0 to 3
  int shift;         // bits that the rounding of the samples dropped
  int32_t tau;       // most that a clipped difference counts
  int32_t limits[7]; // where an activity ends and the next one begins
  ptrdiff_t pairOffset[WV_FILTER_PAIRS]; // from the middle to the first sample
  int tapCount;
  // For a tap after the first 24, 3 times the component plus 0 for the
  // difference along the row, 1 along the column and 2 along the diagonals
  int8_t feature[WV_FILTER_TAP_ROW];
  uint8_t used[16]; // 255 for an activity that has any tap
  // The taps in 2^-8, by tap and activity, and again by activity and tap
  int8_t tap[WV_FILTER_TAP_ROW][16];
  int8_t tapRow[WV_ACTIVITIES][WV_FILTER_TAP_ROW];
} wv_filter_params;

// Samples from a row of a plane to the next one
static inline ptrdiff_t wv_filter_stride(int cols) {
  return (cols + 3 * WV_FILTER_EDGE + 31) & ~31;
}

static inline int32_t wv_saturate16(int32_t v) {
  return v < -32768 ? -32768 : v > 32767 ? 32767 : v;
}

static inline int32_t wv_clip(int32_t v, int32_t limit) {
  return v < -limit ? -limit : v > limit ? limit : v;
}

// How far the sum of the two neighbours is from twice the sample at p
static inline int32_t wv_second_difference(const int32_t *p, ptrdiff_t step) {
  return wv_wrap_sub(wv_wrap_add(p[-step], p[step]), wv_wrap_add(p[0], p[0]));
}

// The rows y - 3 to y + 3 of a plane, in the one of the two that it has
typedef struct {
  const int16_t *low[2 * WV_FILTER_REACH + 1];
  const int32_t *all[2 * WV_FILTER_REACH + 1];
} wv_filter_rows;

// at is the index of the first sample of row y.
WV_INLINE wv_filter_rows wv_filter_rows_at(const wv_filter_plane *plane,
                                           ptrdiff_t at, ptrdiff_t stride) {
  wv_filter_rows rows;
  for (int i = 0; i <= 2 * WV_FILTER_REACH; ++i) {
    const ptrdiff_t row = at + (i - WV_FILTER_REACH) * stride;
    rows.low[i] = plane->kind == WV_WIDE ? NULL : plane->low + row;
    rows.all[i] = plane->kind == WV_WIDE ? plane->all + row : NULL;
  }
  return rows;
}

// activities, one row after another

// The activity of a sample is a sum over 5 x 5 samples. sum has the last five
// rows added up, for the changes along the rows and along the columns, and ring
// is the row that leaves the sum and is written again with the one that enters.
// All of them point to the first sample.
typedef struct {
  uint16_t *sum[2];
  uint16_t *ring[2];
  uint8_t *activity; // of the row
} wv_filter_sums;

// The rows of a filter in the vectors of this machine. at is the index of the
// first sample of the row in the planes. A machine without vectors has only
// apply, and finds the activities by patches.
typedef struct {
  // Rounds the samples of a component to the low 16 bits of a plane. range gets
  // the smallest and the largest one before that.
  void (*round)(int16_t *plane, const int32_t *samples, int rows, int cols,
                int shift, int32_t range[2]);
  // Adds the changes of a row to the sums and takes off those of the ring
  void (*gradients)(const wv_filter_sums *sums, const wv_filter_plane *plane,
                    ptrdiff_t at, ptrdiff_t stride, int cols);
  // Sums to activities
  void (*activities)(const wv_filter_sums *sums, int cols,
                     const wv_filter_params *filter);
  // Filters a row of samples. plane has the component and then the others.
  void (*apply)(int32_t *samples, const wv_filter_plane *plane, ptrdiff_t at,
                ptrdiff_t stride, int cols, const uint8_t *activity,
                const wv_filter_params *filter);
} wv_filter_kernels;
const wv_filter_kernels *wv_pick_filter_kernels(void);

// Memory for the sums, or for a patch when that takes more
size_t wv_filter_sums_bytes(int cols);
void wv_filter_sums_init(wv_filter_sums *sums, uint16_t *space, int cols);
// The activities of row y. It is called for all the rows from -4 on, and those
// under 0 only fill the sums.
void wv_filter_activity_row(wv_filter_sums *sums, const wv_filter_plane *plane,
                            int y, int cols, const wv_filter_params *filter,
                            const wv_filter_kernels *kernels, uint16_t *space);

// activities, a patch at a time in plain C

typedef struct {
  uint16_t sum[2][WV_FILTER_PATCH * WV_FILTER_PATCH];
  uint16_t rowSums[(WV_FILTER_PATCH + 4) * WV_FILTER_PATCH];
  uint8_t activity[WV_FILTER_PATCH * WV_FILTER_PATCH];
} wv_filter_patch;
// samples is the first one of the patch in a plane of 32 bits.
void wv_filter_patch_activities(wv_filter_patch *patch, const int32_t *samples,
                                ptrdiff_t stride, int rows, int cols,
                                const wv_filter_params *filter);

// planes and filters

size_t wv_filter_plane_bytes(int rows, int cols);
// Rounds a component into buffer, which has that many bytes
void wv_filter_plane_make(wv_filter_plane *plane, void *buffer,
                          const int32_t *samples, int rows, int cols,
                          int shift);

// The components that the filters of depth 0 look at, the first ones with
// levels. There is one more than a filter needs, because it leaves its own
// component out. They are rounded before any filter runs, so all the filters
// see the samples as they were.
typedef struct {
  wv_filter_plane plane[1 + WV_MAX_CROSS_TAPS / 3];
  int component[1 + WV_MAX_CROSS_TAPS / 3];
  int count;
} wv_filter_sources;
void wv_filter_sources_make(wv_filter_sources *sources, const int32_t *samples,
                            const wv_tile *tile, uint8_t *work);

// The planes of the filter of a component at depth 0, its own first and then
// the others. buffer gets its own one if it is not in sources.
void wv_filter_planes_of(wv_filter_plane *planes, const int32_t *samples,
                         const wv_tile *tile, int component,
                         const wv_filter_sources *sources, void *buffer);

// The filter that a tile gives a component at a depth
void wv_filter_params_of(wv_filter_params *filter, const wv_tile *tile,
                         int depth, int component);

#endif // GEOZL_WAVELET_DECODE_FILTER_H
