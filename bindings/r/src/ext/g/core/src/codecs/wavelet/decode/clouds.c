// The heights of the clouds at every pixel, from one for every block. clouds.h
// says what they are for.

#include "clouds.h"

// How much of the height is left at every distance to the border, in 2^-15.
// It is 3 t^2 - 2 t^3 for t = distance / WV_FADE.
static const uint16_t fading[WV_FADE] = {
    0, 645, 2427, 5120, 8495, 12326, 16384, 20442, 24273, 27648, 30341, 32123};

wv_heights wv_cloud_heights(const wv_tile *tile) {
  wv_heights heights = {tile->cloudHeight,
                        tile->paddedRows / 64,
                        tile->paddedCols / 64,
                        64,
                        0,
                        1};
  for (int i = 0; i < heights.rows * heights.cols; ++i) {
    heights.top = wv_max(heights.top, heights.height[i]);
    heights.flat &= heights.height[i] == heights.height[0];
  }
  return heights;
}

// As many passes as it takes for none of them to move a pixel by more than
// 104 / 256
wv_passes wv_shift_passes(int32_t shift, int top) {
  const int32_t size = shift < 0 ? -shift : shift;
  wv_passes passes = {0, 0};
  if (size > 0 && top > 0) {
    passes.count = wv_max(1, (size * top + 103) / 104);
    passes.shift = (size * 512 / passes.count + 1) >> 1;
    passes.shift = shift < 0 ? -passes.shift : passes.shift;
  }
  return passes;
}

void wv_fade_heights(uint16_t *height, int p, int length, int n) {
  const int border = wv_min(p, length - 1 - p);
  if (border < WV_FADE)
    for (int i = 0; i < n; ++i)
      height[i] =
          (uint16_t)((height[i] * (uint32_t)fading[border] + 16384) >> 15);
}

// Returns the block whose center is the last one before sample i, and part gets
// how far the sample is on the way to the next center, 0 to 128. Before the
// first center and after the last one a sample is as high as at the center, and
// for the last one that is part 128 of the block before it.
static int find_block(const wv_heights *heights, int i, int blocks, int *part) {
  const int last = 128 * (blocks - 1);
  const int at =
      wv_clamp((2 * i + 1) * (64 / heights->blockSide) - 64, 0, last);
  const int block = wv_min(at >> 7, wv_max(blocks - 2, 0));
  *part = at - 128 * block;
  return block;
}

// A sample for every pixel of a row of blocks, on the straight lines between
// the values at their centers. The samples are 128 times the values, shift bits
// down.
static void draw_lines(uint16_t *out, const int32_t *center, int blocks,
                       int blockSide, int shift) {
  const int half = blockSide / 2;
  for (int i = 0; i < half; ++i)
    out[i] = (uint16_t)(128 * center[0] >> shift);
  out += half;
  for (int c = 0; c + 1 < blocks; ++c, out += blockSide) {
    const int32_t slope = 64 / blockSide * (center[c + 1] - center[c]);
    const int32_t start = 128 * center[c] + slope; // half a pixel further
    for (int i = 0; i < blockSide; ++i)
      out[i] = (uint16_t)((start + 2 * slope * i) >> shift);
  }
  for (int i = 0; i < half; ++i)
    out[i] = (uint16_t)(128 * center[blocks - 1] >> shift);
}

// The sum of rows y and y + 1 is 256 times their mean, and with the 128 of
// draw_lines that makes 2^15, so three bits go.
void wv_row_heights(uint16_t *out, const wv_heights *heights, int y, int rows) {
  const int below = heights->rows > 1 ? heights->cols : 0; // the next block
  int32_t center[WV_MAX_TILE_SIDE / 32];
  int part, nextPart;
  const int block = find_block(heights, y, heights->rows, &part);
  const int nextBlock =
      find_block(heights, wv_min(y + 1, rows - 1), heights->rows, &nextPart);
  const uint8_t *row = heights->height + block * heights->cols;
  const uint8_t *next = heights->height + nextBlock * heights->cols;
  for (int i = 0; i < heights->cols; ++i)
    center[i] = (128 - part) * row[i] + part * row[i + below] +
                (128 - nextPart) * next[i] + nextPart * next[i + below];
  draw_lines(out, center, heights->cols, heights->blockSide, 3);
  wv_fade_heights(out, y, rows, heights->cols * heights->blockSide);
}

void wv_pair_heights(uint16_t *pairs, const wv_heights *heights) {
  const int cols = heights->cols * heights->blockSide;
  for (int r = 0; r < heights->rows; ++r, pairs += cols) {
    int32_t center[WV_MAX_TILE_SIDE / 32];
    for (int i = 0; i < heights->cols; ++i)
      center[i] = heights->height[r * heights->cols + i];
    draw_lines(pairs, center, heights->cols, heights->blockSide, 0);
    for (int x = 0; x + 1 < cols; ++x)
      pairs[x] = (uint16_t)(pairs[x] + pairs[x + 1]);
    pairs[cols - 1] = (uint16_t)(2 * pairs[cols - 1]);
  }
}

// Sixteen rows never cross the center of a block, so they are on one line
// between two rows of pairs.
void wv_column_heights(uint16_t *out, const uint16_t *pairs,
                       const wv_heights *heights, int y) {
  const int cols = heights->cols * heights->blockSide;
  for (int r = 0; r < WV_SHIFT_LANES; r += 16) {
    int part, nextPart;
    const int block = find_block(heights, y + r, heights->rows, &part);
    const int same =
        find_block(heights, y + r + 1, heights->rows, &nextPart) == block;
    const int slope = same ? nextPart - part : 0;
    const uint16_t *above = pairs + (ptrdiff_t)block * cols;
    const uint16_t *below = heights->rows > 1 ? above + cols : above;
    for (int x = 0; x < cols; ++x) {
      const int32_t d = below[x] - above[x], start = 128 * above[x] + part * d;
      uint16_t *column = out + (ptrdiff_t)x * WV_SHIFT_LANES + r;
      for (int i = 0; i < 16; ++i)
        column[i] = (uint16_t)((start + slope * d * i) >> 3);
    }
  }
  for (int x = 0; x < WV_FADE; ++x) {
    const int right = cols - 1 - x;
    wv_fade_heights(out + (ptrdiff_t)x * WV_SHIFT_LANES, x, cols,
                    WV_SHIFT_LANES);
    wv_fade_heights(out + (ptrdiff_t)right * WV_SHIFT_LANES, right, cols,
                    WV_SHIFT_LANES);
  }
}
