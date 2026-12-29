// How far the bands of a tile are shifted. The satellite sees the bands one
// after another, so a cloud stands somewhere else in each of them, and the
// higher it is the further away. A tile has a shift for every band and the
// height of the clouds in every block of 64 x 64 pixels, 0 to 7. shift times
// height is in 1/256 pixel.
//
// The heights stand at the centers of the blocks, with straight lines between
// them. Near the borders of the tile they fade to 0, so nothing comes from
// outside. mix.c shifts the bands back with them and the encoder shifts them
// first, both with the same integers.

#ifndef GEOZL_WAVELET_DECODE_CLOUDS_H
#define GEOZL_WAVELET_DECODE_CLOUDS_H

#include "tile.h"

#define WV_SHIFT_LANES 32 // rows that are shifted together along the columns
#define WV_FADE 12        // samples from the border over which the heights fade

// The heights of a tile, rows x cols blocks
typedef struct {
  const uint8_t *height;
  int rows, cols;
  int blockSide; // pixels
  int top;       // the largest height
  int flat;      // all of them are the same
} wv_heights;
wv_heights wv_cloud_heights(const wv_tile *tile);

// A shift is done in passes of a filter over the samples, each one by a small
// part of it. mix.c explains the filter.
typedef struct {
  int count; // 0 leaves the axis alone
  int shift; // of one pass. At height 8 it is in 2^-13 pixels.
} wv_passes;
// The passes for a shift, when the largest height is top
wv_passes wv_shift_passes(int32_t shift, int top);

// A height at a pixel is in 2^-12, and it is the mean of the pixel and the next
// one, which is what a pass needs.

// The heights of all the columns of row y, faded for an axis of rows samples
void wv_row_heights(uint16_t *out, const wv_heights *heights, int y, int rows);

// The same for WV_SHIFT_LANES rows from y on and with the axis along the
// columns, column after column. pairs comes from wv_pair_heights, which needs
// to run once for a tile. It has 128 times the height of columns x and x + 1
// together, a row for every row of blocks.
void wv_pair_heights(uint16_t *pairs, const wv_heights *heights);
void wv_column_heights(uint16_t *out, const uint16_t *pairs,
                       const wv_heights *heights, int y);

// Fades n heights that are all at sample p of an axis of length samples
void wv_fade_heights(uint16_t *height, int p, int length, int n);
// How far p is from the closer border, at most WV_FADE
static inline int wv_border_distance(int p, int length) {
  return wv_min(wv_min(p, length - 1 - p), WV_FADE);
}

#endif // GEOZL_WAVELET_DECODE_CLOUDS_H
