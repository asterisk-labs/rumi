// From the levels of a tile to its components. A tile has a low band, which is
// a small copy of every component, and three subbands of details for every
// depth. From the largest depth to depth 0 the steps are the same.
//
//   dequant.c   the levels of the three subbands become coefficients, those of
//               the low band did so before the first depth
//   wave.c      the low band and they become a low band twice as large
//   filter.c    a filter goes over that, only at depths 2, 1 and 0
//
// What comes out of depth 0 are the components at full size.

#include "synth.h"

// Bytes of all the components when they were halved that many times
static size_t count_bytes(const wv_tile *tile, int halvings) {
  return (size_t)tile->components * (size_t)(tile->paddedRows >> halvings) *
         (size_t)(tile->paddedCols >> halvings) * sizeof(int32_t);
}

// Two low bands are in use at a time, the one that a depth reads and the one
// that it makes. Two buffers take turns, and the largest low bands that go in
// them are halved once and twice. The one at full size goes to the caller.
static size_t count_low_bytes(const wv_tile *tile) {
  return WV_ROUND_UP(count_bytes(tile, 1)) + WV_ROUND_UP(count_bytes(tile, 2));
}

// The two buffers, the peaks, and what the wavelet or the filter needs
size_t wv_synth_work(const wv_tile *tile) {
  return WV_ALIGN + count_low_bytes(tile) + WV_ROUND_UP(sizeof(wv_peaks)) +
         wv_max_size(wv_wave_work(tile->paddedRows / 2, tile->paddedCols / 2),
                     wv_filter_work(tile));
}

// The low band and the coefficients of a depth to the next low band, for all
// the components
static void join_subbands(int32_t *dst, const int32_t *low,
                          const int32_t *coefficients, wv_peaks peak,
                          const wv_tile *tile, int depth, void *work) {
  const int rows = tile->paddedRows >> (depth + 1);
  const int cols = tile->paddedCols >> (depth + 1);
  const size_t n = (size_t)rows * (size_t)cols;
  for (int c = 0; c < tile->components; ++c) {
    const int32_t *high[3];
    const uint32_t *highPeak[3];
    for (int i = 0; i < 3; ++i) {
      high[i] = coefficients + (size_t)(i * tile->components + c) * n;
      highPeak[i] = peak[i][c];
    }
    wv_wave_up(dst + (size_t)c * 4 * n, low + (size_t)c * n, high, highPeak,
               wv_peak_rows(depth), rows, cols, depth == 0, work);
  }
}

void wv_synth(int32_t *samples, int32_t *levels, const uint8_t *contexts,
              const wv_tile *tile, void *work) {
  uint8_t *base = wv_aligned(work), *afterLow = base + count_low_bytes(tile);
  int32_t *const buffer[2] = {
      (void *)base, (void *)(base + WV_ROUND_UP(count_bytes(tile, 1)))};
  uint32_t(*peak)[WV_MAX_BANDS][WV_PEAK_SLICES] = (void *)afterLow;
  void *rest = afterLow + WV_ROUND_UP(sizeof(wv_peaks));
  const int32_t *low = levels;
  size_t at = count_bytes(tile, tile->depths) / sizeof(int32_t);
  wv_dequant_low(levels, tile);
  for (int depth = tile->depths - 1; depth >= 0; --depth) {
    int32_t *dst = depth == 0 ? samples : buffer[(depth - 1) & 1];
    wv_dequant_high(levels + at, contexts + at, tile, depth, peak);
    join_subbands(dst, low, levels + at, peak, tile, depth, rest);
    if (wv_has_filter(tile, depth))
      wv_filter(dst, tile, depth, rest);
    at += 3 * (count_bytes(tile, depth + 1) / sizeof(int32_t));
    low = dst;
  }
}
