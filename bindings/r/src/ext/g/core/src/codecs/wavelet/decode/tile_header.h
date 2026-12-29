// What the reader and the writer of a tile header share. The fields have to be
// coded with the same counts on both sides, so the counts are here. The order
// of the fields is in tile_header.c, and in encode/tile_header.c again.

#ifndef GEOZL_WAVELET_DECODE_TILE_HEADER_H
#define GEOZL_WAVELET_DECODE_TILE_HEADER_H

#include "matrix.h"
#include "tables.h"
#include "tile.h"

// The frequencies of a symbol add up to this, and the state of the coder never
// stays under it.
#define WV_RANS_ONE 65536u
#define WV_MAX_CHOICES 11       // most values of a field with counts
#define WV_VECTOR_MODELS 64     // of a vector, two an octave
#define WV_OPEN_SYMBOL 15       // stands for itself and for all that is larger
#define WV_MAX_ZEROS 20         // of the Exp-Golomb code after it
#define WV_MAX_VALUE (1u << 24) // largest magnitude in a vector
// The row of wvt_scale that says whether a component has any levels
#define WVT_SCALE_HAS_LEVELS 7

// How a vector codes its numbers. freq has the frequencies of 16 symbols, of
// 2^12, and rawBits bits go below every symbol. The first models are the
// contexts of the low band, one of every two. The last ones keep the symbols of
// its largest contexts and have more raw bits.
typedef struct {
  const uint16_t *freq;
  int rawBits;
} wv_vector_model;

// Counts of how much smaller than wv_max_depths the depths are, and of the
// classes less one
static const uint32_t WV_DEPTHS_COUNT[WV_MAX_DEPTHS] = {70, 1, 1, 1, 1, 1, 1};
static const uint32_t WV_CLASSES_COUNT[WV_MAX_CLASSES] = {8, 1, 1, 6,
                                                          1, 1, 1, 3};
// A grid is the class map or the cloud heights. Its values are under 8, and an
// 8 stands for a neighbour that is outside.
#define WV_GRID_VALUES 8
_Static_assert(WV_MAX_CLASSES <= WV_GRID_VALUES &&
                   WV_MAX_CLOUD_HEIGHT < WV_GRID_VALUES,
               "a grid has no room for so many values");
// What a value adds to its own count when it was coded
#define WV_GRID_ADDS 8
#define WV_KIND_ADDS 2

// The first counts of a value of a grid after its neighbours
static inline void wv_grid_count(uint32_t count[WV_GRID_VALUES], int values,
                                 int left, int above) {
  for (int i = 0; i < values; ++i)
    count[i] = (uint32_t)(8 / values + 8 * (i == left) + 8 * (i == above));
}

// The counts of the precision of a row of angles, from the one of the row
// before. They fall slowly from row to row.
static inline void wv_precision_count(uint32_t count[WV_ANGLE_BITS],
                                      int before) {
  for (int i = 0; i < WV_ANGLE_BITS; ++i)
    count[i] = i == before                          ? 16
               : i == before - 1                    ? 12
               : i == before - 2 || i == before + 1 ? 6
                                                    : 1;
}

// The first counts of the kinds of filter of a depth. Returns how many kinds
// there are.
static inline int wv_kind_count(uint32_t count[WV_FILTER_KINDS], int depth) {
  count[WV_FILTER_NONE] = depth > 0 ? 3 : 6;
  count[WV_FILTER_ONE] = depth > 0 ? 3 : 1;
  count[WV_FILTER_BY_ACTIVITY] = 1;
  return depth > 0 ? 2 : WV_FILTER_KINDS;
}

// n counts, at least 2, to frequencies that add up to 2^16, none of them 0
void wv_frequencies(uint16_t *freq, const uint32_t *count, int n);
wv_vector_model wv_find_vector_model(int model);
// Whether any of n values is not in -limit to limit
int wv_any_outside(const int32_t *values, int n, int32_t limit);
// The sum of the magnitudes of all the weights of a band
int64_t wv_ref_weights_size(const wv_tile *tile, int band);
// The scale of subband s is coded as its distance to this guess. scale has the
// component up to s - 1, and last is the component before it, or NULL.
int wv_guess_scale(const uint8_t *scale, const uint8_t *last, int s);
// The row of wvt_scale for the scale of subband s
int wv_scale_row(const uint8_t *last, int s, int depths);

#endif // GEOZL_WAVELET_DECODE_TILE_HEADER_H
