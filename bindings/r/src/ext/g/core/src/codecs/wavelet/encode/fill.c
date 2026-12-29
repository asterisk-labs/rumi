// Values for the pixels without data, which would cost many bits as zeros.
//
// The decoder never shows them, because the mask says where the holes are, so
// the best values are the cheapest ones. A step at the border of a hole is what
// costs, and there are two cases.
//
// - Where every band has a hole, as out of the swath, a band goes on with its
//   nearest pixel. Then the hole is smoothed three times, each one wider than
//   the one before, so that the values fade into a plane without detail.
// - Where only some bands have a hole, those take their nearest pixel and no
//   more. The other bands have detail there, and so do the components.
//
// find_nearest is the first part of the file and fade the second one.

#include "encoder.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FAR 1e20f               // no pixel is as far
#define WIDEST 32               // sigma of the last smoothing, in pixels
#define MOST_REACH (4 * WIDEST) // of its filter to each side

// Memory for a tile of rows x cols. Lines have side + 1 values, side being the
// larger of both.
typedef struct {
  void *block;
  int32_t *nearest;       // pixel without a hole that is nearest, for every one
  int32_t *commonNearest; // the same for the holes of all the bands
  int32_t *nearestRow;    // the row of the nearest one in the same column
  float *columnDistance;  // the squared distance to that
  float *smoothed, *halfSmoothed;
  uint8_t *common; // 1 where every band has a hole
  uint8_t *left;   // 1 where a band still has one
  uint8_t *needed; // 1 for the rows that have a common hole
  // lines of lowest_parabolas
  int32_t *owner, *stack;
  float *start;
  // of the smoothing
  float *line, *taps;
} fill_work;

static void take_arrays(fill_work *w, wv_arena *a, size_t rows, size_t cols) {
  const size_t area = rows * cols, side = (rows > cols ? rows : cols) + 1;
  w->nearest = wv_arena_take(a, area * sizeof(*w->nearest));
  w->commonNearest = wv_arena_take(a, area * sizeof(*w->commonNearest));
  w->nearestRow = wv_arena_take(a, area * sizeof(*w->nearestRow));
  w->columnDistance = wv_arena_take(a, area * sizeof(*w->columnDistance));
  w->smoothed = wv_arena_take(a, area * sizeof(*w->smoothed));
  w->halfSmoothed = wv_arena_take(a, area * sizeof(*w->halfSmoothed));
  w->common = wv_arena_take(a, area);
  w->left = wv_arena_take(a, area);
  w->needed = wv_arena_take(a, rows);
  w->owner = wv_arena_take(a, side * sizeof(*w->owner));
  w->stack = wv_arena_take(a, side * sizeof(*w->stack));
  w->start = wv_arena_take(a, side * sizeof(*w->start));
  w->line = wv_arena_take(a, (cols + 2 * MOST_REACH) * sizeof(*w->line));
  w->taps = wv_arena_take(a, (MOST_REACH + 1) * sizeof(*w->taps));
}

static int make_work(fill_work *w, int rows, int cols) {
  wv_arena arena = {0};
  take_arrays(w, &arena, (size_t)rows, (size_t)cols);
  w->block = malloc(arena.used + WV_ALIGN);
  if (w->block == NULL)
    return WV_MEMORY;
  arena = (wv_arena){.base = wv_aligned(w->block)};
  take_arrays(w, &arena, (size_t)rows, (size_t)cols);
  return WV_OK;
}

// the nearest pixel
//
// The nearest pixel in the same column is easy to find. After that, the squared
// distance from column x of a row to the nearest pixel of all is the lowest of
//
//   columnDistance[q] + (x - q)^2   over the columns q,
//
// which are parabolas of the same shape. A line over them from left to right
// finds the lowest one everywhere, as Felzenszwalb and Huttenlocher do.

// Sets which parabola is the lowest at every x. One of them at least is not
// FAR. stack has the ones that are the lowest somewhere, from left to right,
// and start where each one begins to be.
static void lowest_parabolas(const fill_work *w, const float *height, int n) {
  int32_t *stack = w->stack;
  float *start = w->start;
  int last = -1;
  for (int q = 0; q < n; ++q) {
    float from = -FAR;
    if (height[q] >= FAR)
      continue;
    // the new one hides those that would only begin after it does
    for (; last >= 0; --last) {
      const int p = stack[last];
      from = ((height[q] - height[p]) + (float)(q - p) * (float)(q + p)) /
             (2 * (float)(q - p));
      if (from > start[last])
        break;
    }
    ++last;
    stack[last] = q;
    start[last] = last ? from : -FAR;
  }
  for (int x = 0, i = 0; x < n; ++x) {
    while (i < last && start[i + 1] < (float)x)
      ++i;
    w->owner[x] = stack[i];
  }
}

// Sets nearest. One pixel at least has no hole.
static void find_nearest(fill_work *w, const uint8_t *hole, int rows,
                         int cols) {
  const size_t stride = (size_t)cols;
  for (int x = 0; x < cols; ++x) {
    int last = -1; // row of the last pixel without a hole, going down
    for (int y = 0; y < rows; ++y) {
      const size_t i = (size_t)y * stride + (size_t)x;
      last = hole[i] ? last : y;
      w->nearestRow[i] = last;
    }
    last = -1; // and going up
    for (int y = rows - 1; y >= 0; --y) {
      const size_t i = (size_t)y * stride + (size_t)x;
      const int above = w->nearestRow[i];
      last = hole[i] ? last : y;
      if (above < 0 || (last >= 0 && last - y < y - above))
        w->nearestRow[i] = last;
      const int row = w->nearestRow[i];
      w->columnDistance[i] =
          row < 0 ? FAR : (float)(y - row) * (float)(y - row);
    }
  }
  for (size_t y = 0; y < (size_t)rows; ++y) {
    lowest_parabolas(w, w->columnDistance + y * stride, cols);
    for (size_t x = 0; x < stride; ++x) {
      const int col = w->owner[x];
      w->nearest[y * stride + x] =
          w->nearestRow[y * stride + (size_t)col] * cols + col;
    }
  }
}

// the smoothing

// The taps of a gaussian from its center on. Returns how many follow the
// center.
static int make_gaussian(float *taps, double sigma) {
  const int reach = (int)(4 * sigma + .5);
  double sum = 0;
  for (int i = -reach; i <= reach; ++i)
    sum += exp(-.5 * i * i / (sigma * sigma));
  for (int i = 0; i <= reach; ++i)
    taps[i] = (float)(exp(-.5 * i * i / (sigma * sigma)) / sum);
  return reach;
}

static void add_pair(float *restrict out, const float *restrict a,
                     const float *restrict b, float w, int n) {
  for (int x = 0; x < n; ++x)
    out[x] += w * (a[x] + b[x]);
}

static void set_scaled(float *restrict out, const float *restrict a, float w,
                       int n) {
  for (int x = 0; x < n; ++x)
    out[x] = w * a[x];
}

// Smooths a plane along the rows and then down the columns, the latter only for
// the needed rows
static void smooth(const fill_work *w, const float *plane, int rows, int cols,
                   int reach) {
  const size_t stride = (size_t)cols;
  const float *taps = w->taps;
  float *line = w->line; // a row with its mirror at both sides
  for (int y = 0; y < rows; ++y) {
    float *out = w->halfSmoothed + (size_t)y * stride;
    const float *row = plane + (size_t)y * stride;
    memcpy(line + reach, row, stride * sizeof(*line));
    for (int i = 1; i <= reach; ++i) {
      line[reach - i] = row[wv_mirror(-i, cols)];
      line[reach + cols - 1 + i] = row[wv_mirror(cols - 1 + i, cols)];
    }
    set_scaled(out, line + reach, taps[0], cols);
    for (int i = 1; i <= reach; ++i)
      add_pair(out, line + reach - i, line + reach + i, taps[i], cols);
  }
  for (int y = 0; y < rows; ++y) {
    float *out = w->smoothed + (size_t)y * stride;
    if (!w->needed[y])
      continue;
    set_scaled(out, w->halfSmoothed + (size_t)y * stride, taps[0], cols);
    for (int i = 1; i <= reach; ++i)
      add_pair(out, w->halfSmoothed + (size_t)wv_mirror(y - i, rows) * stride,
               w->halfSmoothed + (size_t)wv_mirror(y + i, rows) * stride,
               taps[i], cols);
  }
}

// Smooths the common holes of a plane three times. Each time starts from what
// the one before left, so the values near the border change little and the ones
// far from it a lot.
static void fade(fill_work *w, float *plane, int rows, int cols) {
  static const double sigma[3] = {2, 8, WIDEST};
  const size_t area = (size_t)rows * (size_t)cols;
  for (size_t y = 0; y < (size_t)rows; ++y)
    w->needed[y] =
        memchr(w->common + y * (size_t)cols, 1, (size_t)cols) != NULL;
  for (int k = 0; k < 3; ++k) {
    smooth(w, plane, rows, cols, make_gaussian(w->taps, sigma[k]));
    for (size_t i = 0; i < area; ++i)
      if (w->common[i])
        plane[i] = w->smoothed[i];
  }
}

// all of it

typedef enum { NO_HOLES, SOME_HOLES, ALL_HOLES } extent;

static extent extent_of(const uint8_t *hole, size_t n) {
  if (memchr(hole, 1, n) == NULL)
    return NO_HOLES;
  return memchr(hole, 0, n) == NULL ? ALL_HOLES : SOME_HOLES;
}

static void copy_nearest(float *plane, const uint8_t *hole,
                         const int32_t *nearest, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (hole[i])
      plane[i] = plane[nearest[i]];
}

// The holes of a band get its nearest pixel, or 1 when it has none
static void fill_band(fill_work *w, float *plane, const uint8_t *hole, int rows,
                      int cols) {
  const size_t area = (size_t)rows * (size_t)cols;
  const extent holes = extent_of(hole, area);
  for (size_t i = 0; i < area && holes == ALL_HOLES; ++i)
    plane[i] = 1;
  if (holes == SOME_HOLES) {
    find_nearest(w, hole, rows, cols);
    copy_nearest(plane, hole, w->nearest, area);
  }
}

// The same for a tile with holes in every band. In them the band goes on with
// the nearest pixel that has data in some band. When it is a hole of this band,
// the place is still empty and is filled like the other holes of the band.
static void fill_band_with_common(fill_work *w, float *plane,
                                  const uint8_t *hole, int rows, int cols) {
  const size_t area = (size_t)rows * (size_t)cols;
  copy_nearest(plane, w->common, w->commonNearest, area);
  for (size_t i = 0; i < area; ++i)
    w->left[i] = w->common[i] ? hole[w->commonNearest[i]] : hole[i];
  fill_band(w, plane, w->left, rows, cols);
  fade(w, plane, rows, cols);
}

int wve_fill_holes(float *x, const uint8_t *holes, int bands, int rows,
                   int cols) {
  const size_t area = (size_t)rows * (size_t)cols;
  fill_work w;
  int some;
  if (make_work(&w, rows, cols) != WV_OK)
    return WV_MEMORY;
  memcpy(w.common, holes, area);
  for (size_t b = 1; b < (size_t)bands; ++b)
    for (size_t i = 0; i < area; ++i)
      w.common[i] &= holes[b * area + i];
  some = extent_of(w.common, area) == SOME_HOLES;
  if (some) {
    find_nearest(&w, w.common, rows, cols);
    memcpy(w.commonNearest, w.nearest, area * sizeof(*w.nearest));
  }
  for (size_t b = 0; b < (size_t)bands; ++b)
    if (some)
      fill_band_with_common(&w, x + b * area, holes + b * area, rows, cols);
    else
      fill_band(&w, x + b * area, holes + b * area, rows, cols);
  free(w.block);
  return WV_OK;
}
