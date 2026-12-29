// The steps that synth.c takes from levels to components. The planes hold
// samples, integers with wv_pixel_shift() bits after the point. Depth 0 is the
// full size, and the subbands of a depth have half the rows and half the
// columns of what they make.

#ifndef GEOZL_WAVELET_DECODE_SYNTH_H
#define GEOZL_WAVELET_DECODE_SYNTH_H

#include "common/simd.h"
#include "tile.h"

// dequant.c

// What one level is worth in samples. In the low band a level v is
// (v mul + half) >> shift, and in the others v counts 64 and gets an offset
// first. HH has another step than HL and LH, diagonal is 1 for it.
typedef struct {
  uint32_t mul;
  int shift;
} wv_dequant_step;
wv_dequant_step wv_high_step(const wv_tile *tile, int depth, int diagonal);
wv_dequant_step wv_low_step(const wv_tile *tile);
// constant times the part of the quantizer step that is not a power of two, 1
// to 2, where 1 is 2^30
uint64_t wv_step_times(const wv_tile *tile, uint32_t constant);

// The low bands of all the components from levels to samples, in place
void wv_dequant_low(int32_t *low, const wv_tile *tile);

// The largest absolute coefficient of every slice of a subband, by subband and
// component. 0 says that all of the slice is 0. A slice is as high as a cell of
// the class map, and 8 rows where there are no classes.
#define WV_PEAK_SLICES (WV_MAX_TILE_SIDE / 16) // most slices of a subband
typedef uint32_t wv_peaks[3][WV_MAX_BANDS][WV_PEAK_SLICES];
static inline int wv_peak_rows(int depth) { return depth < 3 ? 8 >> depth : 8; }

// The three subbands of a depth from levels to coefficients of the components,
// in place. They come as HL of all the components, then LH, then HH.
void wv_dequant_high(int32_t *levels, const uint8_t *contexts,
                     const wv_tile *tile, int depth, wv_peaks peak);

// wave.c

// One component from a depth to the next finer one. low and high, which are HL,
// LH and HH, have rows x cols samples and dst gets twice as many of both. peak
// has the largest ones of every slice of sliceRows rows. finest is 1 at depth
// 0, which has a wavelet of its own.
size_t wv_wave_work(int rows, int cols);
void wv_wave_up(int32_t *dst, const int32_t *low, const int32_t *const high[3],
                const uint32_t *const peak[3], int sliceRows, int rows,
                int cols, int finest, void *work);

// filter.c

// The filters of all the components at a depth of 0 to 2, in place
size_t wv_filter_work(const wv_tile *tile);
void wv_filter(int32_t *samples, const wv_tile *tile, int depth, void *work);
// The first seven are where one activity ends and the next one begins. The last
// one is the most that a difference counts in the clipped taps.
void wv_filter_limits(int32_t limits[8], const wv_tile *tile, int depth);

#endif // GEOZL_WAVELET_DECODE_SYNTH_H
