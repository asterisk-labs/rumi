// Lines up the bands of a tile with clouds.
//
// The bands of a satellite look at the ground from slightly different angles,
// and they come on a grid where the ground matches. A cloud is higher, so every
// band sees it at another place, further away the higher it is. This file finds
// a shift for every band and a height for every block of 64 x 64 pixels, and
// moves a pixel of band b by
//
//   shift[b] times height / 4   in 1/64 pixel, down the rows and along them,
//
// where the height goes in straight lines from the center of a block to those
// of its neighbours. Where there are no clouds the height is 0. The decoder
// moves the bands back. The right shifts are the ones that make the bands look
// most alike, which align_slope.h measures in bits.
//
// wve_find_shift looks for them in this order.
//
// 1. make_pyramid halves the tile up to three times. A cloud that is 8 pixels
//    away is 1 pixel away in the smallest one, and a search only sees that far.
// 2. search_flat finds the shifts with one height for the whole tile, from the
//    smallest size to the largest.
// 3. search_local gives every block its height. It works with half the rows and
//    columns first, and changes heights and shifts in turns.
// 4. The tile is aligned when all that saves more than WORTH of its bits.
//
// wve_find_shift_to_refs does it again for a tile with references. The heights
// are known by then and the references do not move, so only the shifts change.
//
// The four headers are parts of this file, and each one needs those before it.
//
//   align_move.h    moves a plane
//   align_cells.h   the wavelet of a plane, in cells of 4 x 4 coefficients
//   align_slope.h   what the cells cost, and how that changes with the shifts
//   align_search.h  the shifts that cost least, at one size of the tile

#include "codecs/wavelet/decode/clouds.h"

#include "algebra.h"
#include "encoder.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MOST_BANDS (WV_MAX_BANDS + WV_MAX_REFS)

#include "align_move.h"

#include "align_cells.h"

#include "align_slope.h"

#include "align_search.h"

static const wv_heights ONE_HEIGHT = {(const uint8_t *)"\4", 1, 1, 0, FLAT, 1};

int wve_align(float *x, const wv_tile *tile) {
  const int rows = tile->paddedRows, cols = tile->paddedCols;
  const wv_heights heights = wv_cloud_heights(tile);
  float *turned =
      malloc((2 * WV_SHIFT_LANES + RING) * (size_t)cols * sizeof(*turned) +
             height_field_bytes(heights.rows, rows, cols));
  height_field field;
  if (turned == NULL)
    return WV_MEMORY;
  float *coefs = turned + 2 * WV_SHIFT_LANES * (size_t)cols;
  set_height_field(&field, heights, 1, rows, cols, coefs + RING * (size_t)cols);
  for (int b = 0; b < tile->bands; ++b, x += (size_t)rows * (size_t)cols) {
    axis_shift down, along;
    set_axis_shift(&down, tile->shift[b][0], &field);
    set_axis_shift(&along, tile->shift[b][1], &field);
    for (int y = 0; y < rows && along.passes.count > 0; y += WV_SHIFT_LANES) {
      float *at = x + (size_t)y * (size_t)cols;
      move_along(at, cols, at, cols, &field, &along, y, turned);
    }
    const row_mover mover = {&field, &down, x, -1, cols, coefs};
    for (int last = 1;
         last < rows - 1 + down.passes.count && down.passes.count > 0; ++last)
      move_rows(&mover, last);
  }
  free(turned);
  return WV_OK;
}

// shifts

// Moves all the bands together, so that the furthest ones at both sides are at
// the same distance
static void center_shifts(band_shift *shift, int bands) {
  for (int axis = 0; axis < 2; ++axis) {
    int32_t low = shift[0][axis], high = shift[0][axis];
    for (int b = 1; b < bands; ++b) {
      low = wv_min(low, shift[b][axis]);
      high = wv_max(high, shift[b][axis]);
    }
    const int32_t middle = (int32_t)rint((low + high) / 2.);
    for (int b = 0; b < bands; ++b)
      shift[b][axis] -= middle;
  }
}

static int32_t largest_shift(band_shift *shift, int bands) {
  int32_t largest = 0;
  for (int b = 0; b < bands; ++b)
    largest = wv_max(largest, wv_max(abs(shift[b][0]), abs(shift[b][1])));
  return largest;
}

// How far apart the bands are, the two axes together
static int32_t shift_range(band_shift *shift, int bands) {
  int32_t range = 0;
  for (int axis = 0; axis < 2; ++axis) {
    int32_t low = shift[0][axis], high = shift[0][axis];
    for (int b = 1; b < bands; ++b) {
      low = wv_min(low, shift[b][axis]);
      high = wv_max(high, shift[b][axis]);
    }
    range += high - low;
  }
  return range;
}

static void double_shifts(band_shift *shift, int bands) {
  for (int b = 0; b < bands; ++b)
    for (int axis = 0; axis < 2; ++axis)
      shift[b][axis] *= 2;
}

static void halve_shifts(band_shift *shift, int bands) {
  for (int b = 0; b < bands; ++b)
    for (int axis = 0; axis < 2; ++axis)
      shift[b][axis] /= 2;
}

// the pyramid

#define SIZES 4
#define LOOKS 5 // at the cost of every size, with one height for all

// The tile at several sizes, each one the low band of the one before. A shift
// has half the value in the next size. Sizes after the first one may leave out
// some rows and columns, as WV_SHIFT_LANES of them move at a time.
typedef struct {
  int count;
  plane_set planes[SIZES];
  search search[SIZES];
  float *memory;
} pyramid;

// The low band of a depth of the wavelet. halverRoom has HALVER_ROWS rows.
static void halve_planes(plane_set *out, const plane_set *in, float *room,
                         float *halverRoom) {
  halver h;
  halver_init(&h, in->rows, in->cols, halverRoom);
  *out =
      (plane_set){in->count, in->rows / 2, in->cols / 2, in->cols / 2, {NULL}};
  for (int b = 0; b < in->count; ++b) {
    out->plane[b] = room;
    halver_start(&h);
    for (int y = 0; y < in->rows; ++y) {
      int r = halver_take(&h, in->plane[b] + y * in->stride);
      for (; r >= 0; r = halver_next(&h, r))
        memcpy(room + (ptrdiff_t)r * out->cols, h.low,
               (size_t)out->cols * sizeof(*room));
    }
    room += (ptrdiff_t)out->rows * out->cols;
  }
}

static void free_pyramid(pyramid *p) {
  for (int k = 0; k < p->count; ++k)
    free(p->search[k].memory);
  free(p->memory);
}

// The first bands stay where they are. limit is the longest shift, and the tile
// has blockRows rows of blocks.
static int make_pyramid(pyramid *p, const plane_set *tile, float noise,
                        int first, int32_t limit, int blockRows) {
  const size_t area = (size_t)tile->rows * (size_t)tile->cols;
  const size_t halverRoom = (size_t)(tile->cols + 2) * HALVER_ROWS;
  p->count = 0;
  p->planes[0] = *tile;
  // the sizes after the first one have 1/4 + 1/16 + 1/64 of its samples
  p->memory = malloc((size_t)tile->count * area * 3 / 8 * sizeof(float) +
                     halverRoom * sizeof(float));
  if (p->memory == NULL)
    return WV_MEMORY;
  float *room = p->memory + halverRoom;
  for (int k = 0; k < SIZES; ++k) {
    plane_set *planes = &p->planes[k];
    if (k > 0) {
      const plane_set *larger = &p->planes[k - 1];
      if (wv_min(larger->rows, larger->cols) < 64)
        return WV_OK;
      halve_planes(planes, larger, room, p->memory);
      room +=
          (size_t)planes->count * (size_t)planes->rows * (size_t)planes->cols;
      planes->rows = planes->rows / WV_SHIFT_LANES * WV_SHIFT_LANES;
      planes->cols = planes->cols / WV_SHIFT_LANES * WV_SHIFT_LANES;
    }
    if (search_make(&p->search[k], planes, noise, first, limit >> k,
                    blockRows) != WV_OK) {
      free_pyramid(p);
      return WV_MEMORY;
    }
    p->count = k + 1;
    set_heights(&p->search[k], ONE_HEIGHT);
  }
  return WV_OK;
}

// Moves the bands with one height for the whole tile, from a small size to a
// larger one. The shifts come in the units of the first and leave in those of
// the last.
static void refine_through_sizes(pyramid *p, band_shift *shift, int from,
                                 int to) {
  for (int k = from; k >= to; --k) {
    if (k < from)
      double_shifts(shift, p->planes[0].count);
    refine_shifts(&p->search[k], shift, LOOKS);
  }
}

// the heights

#define HIGHEST 6 // that the search gives
#define HEIGHTS (HIGHEST + 1)

// Bits of the header for a block with the height v and its neighbours as they
// are, two for every step to one of them, up to three steps
static double price_steps(const uint8_t *height, int rows, int cols, int i,
                          int j, int v) {
  const uint8_t *at = height + i * cols + j;
  int steps = 0;
  steps += i > 0 ? wv_min(abs(v - at[-cols]), 3) : 0;
  steps += i + 1 < rows ? wv_min(abs(v - at[cols]), 3) : 0;
  steps += j > 0 ? wv_min(abs(v - at[-1]), 3) : 0;
  steps += j + 1 < cols ? wv_min(abs(v - at[1]), 3) : 0;
  return 2 * steps;
}

// The bits of every block at every height, HEIGHTS numbers a block. A height is
// tried in the whole tile at once. cellBits has room for all the cells. Returns
// the bits of the tile at height 0, where nothing moves.
static double price_heights(double *cost, search *s, band_shift *shift,
                            int rows, int cols, float *cellBits) {
  static const uint8_t heights[HEIGHTS] = {0, 1, 2, 3, 4, 5, 6};
  const int blockSide = s->planes->rows / rows;
  double unmoved = 0;
  memset(cost, 0, (size_t)(rows * cols * HEIGHTS) * sizeof(*cost));
  for (int v = 0; v < HEIGHTS; ++v) {
    const float *cell = cellBits;
    set_heights(s, (wv_heights){heights + v, 1, 1, 0, v, 1});
    const double bits = price_shifts(s, shift, 0, cellBits);
    if (v == 0)
      unmoved = bits;
    for (int depth = 0; depth < 2; ++depth) {
      const int side = 8 << depth;
      const int down = s->planes->rows / side, across = s->planes->cols / side;
      for (int i = 0; i < 3 * down; ++i)
        for (int j = 0; j < across; ++j) {
          const int block =
              i % down * side / blockSide * cols + j * side / blockSide;
          cost[block * HEIGHTS + v] += (double)*cell++;
        }
    }
  }
  return unmoved;
}

// Gives every block its cheapest height, first as if it were alone and then
// with the steps to its neighbours
static void pick_heights(uint8_t *height, const double *cost, int rows,
                         int cols) {
  memset(height, 0, (size_t)(rows * cols));
  for (int pass = 0; pass < 5; ++pass)
    for (int i = 0; i < rows; ++i)
      for (int j = 0; j < cols; ++j) {
        const double *ofBlock = cost + (i * cols + j) * HEIGHTS;
        double least = 0;
        int best = 0;
        for (int v = 0; v < HEIGHTS; ++v) {
          const double bits =
              ofBlock[v] +
              (pass > 0 ? price_steps(height, rows, cols, i, j, v) : 0);
          if (v == 0 || bits < least) {
            least = bits;
            best = v;
          }
        }
        height[i * cols + j] = (uint8_t)best;
      }
}

// How the bits change near some heights. When those of the blocks change by
// d[i] they grow by
//
//   the sum of line[i] d[i] + the sum of bend[i][k] d[i] d[k],
//
// where k is block i or one of its eight neighbours.
typedef struct {
  double *line, *bend; // a number and nine for every block
} surface;

// Adds a cell that costs a d + b d^2 when its own height, which is a mean of
// those of four blocks, changes by d
static void add_cell(surface *f, const corners *c, int cols, double a,
                     double b) {
  for (int k = 0; k < 4; ++k) {
    f->line[c->block[k]] += (double)c->weight[k] * a;
    for (int t = 0; t < 4; ++t) {
      const int down = c->block[t] / cols - c->block[k] / cols;
      const int along = c->block[t] % cols - c->block[k] % cols;
      f->bend[c->block[k] * 9 + 3 * down + along + 4] +=
          (double)c->weight[k] * (double)c->weight[t] * b;
    }
  }
}

// Fits the surface to the bits of every cell in three places, where the heights
// are now, with every block one higher and with every one lower. cellBits has
// the cells of the three one after the other, and so have the heights in near.
static void fit_surface(surface *f, const search *s, const uint8_t *near,
                        const float *cellBits, int rows, int cols) {
  const int n = rows * cols, cells = s->batches * LANES;
  const wv_heights now = heights_of(near, rows, cols, s->planes->rows / rows);
  const uint8_t *higher = near + n, *lower = near + 2 * n;
  memset(f->line, 0, (size_t)n * sizeof(*f->line));
  memset(f->bend, 0, (size_t)n * 9 * sizeof(*f->bend));
  for (int depth = 0, i = 0; depth < 2; ++depth) {
    const int side = 8 << depth;
    const int down = s->planes->rows / side, across = s->planes->cols / side;
    for (int y = 0; y < 3 * down; ++y)
      for (int x = 0; x < across; ++x, ++i) {
        const corners c =
            corners_of(&now, y % down * side + side / 2, x * side + side / 2);
        // how much the height of the cell changed, less than 1 at the limits
        double rise = 0, fall = 0, a = 0, b = 0;
        for (int k = 0; k < 4; ++k) {
          const int at = c.block[k];
          rise += (double)c.weight[k] * (higher[at] - near[at]);
          fall += (double)c.weight[k] * (near[at] - lower[at]);
        }
        const double over = (double)(cellBits[cells + i] - cellBits[i]);
        const double under = (double)(cellBits[2 * cells + i] - cellBits[i]);
        if (rise > .01 && fall > .01) {
          b = (over / rise + under / fall) / (rise + fall);
          a = over / rise - b * rise;
        } else if (rise > .01) {
          a = over / rise;
        } else if (fall > .01) {
          a = -under / fall;
        }
        add_cell(f, &c, cols, a, b);
      }
  }
}

// The heights where the surface and the steps to the neighbours cost least, at
// most two away from where they were
static void find_lowest(uint8_t *height, const uint8_t *from, const surface *f,
                        int rows, int cols) {
  memcpy(height, from, (size_t)(rows * cols));
  for (int pass = 0; pass < 6; ++pass)
    for (int i = 0; i < rows; ++i)
      for (int j = 0; j < cols; ++j) {
        const int at = i * cols + j;
        const double *bend = f->bend + (ptrdiff_t)at * 9;
        double line = f->line[at], least = 0;
        int best = -1;
        for (int k = 0; k < 9; ++k) {
          const int y = i + k / 3 - 1, x = j + k % 3 - 1;
          if (k != 4 && y >= 0 && y < rows && x >= 0 && x < cols)
            line += 2 * bend[k] * (height[y * cols + x] - from[y * cols + x]);
        }
        for (int v = wv_max(from[at] - 2, 0);
             v <= wv_min(from[at] + 2, HIGHEST); ++v) {
          const int d = v - from[at];
          const double bits = line * d + bend[4] * d * d +
                              price_steps(height, rows, cols, i, j, v);
          if (best < 0 || bits < least) {
            least = bits;
            best = v;
          }
        }
        height[at] = (uint8_t)best;
      }
}

// Memory for the heights of a tile with n blocks
typedef struct {
  uint8_t *height; // 4 times n, for the findings, and 3 more for near
  double *cost;    // of price_heights
  surface bits;
  float *cellBits; // three for every cell
} height_work;

static int make_height_work(height_work *w, size_t n, int batches) {
  const size_t cells = (size_t)batches * LANES;
  const size_t doubles = (HEIGHTS + 1 + 9) * n;
  w->cost =
      malloc(doubles * sizeof(double) + 3 * cells * sizeof(float) + 7 * n);
  if (w->cost == NULL)
    return WV_MEMORY;
  w->bits.line = w->cost + HEIGHTS * n;
  w->bits.bend = w->bits.line + n;
  w->cellBits = (float *)(w->cost + doubles);
  w->height = (uint8_t *)(w->cellBits + 3 * cells);
  return WV_OK;
}

// Better heights near the ones that there are, for some shifts
static void refine_heights(search *s, uint8_t *height, band_shift *shift,
                           int rows, int cols, height_work *w) {
  const int n = rows * cols, cells = s->batches * LANES;
  const int blockSide = s->planes->rows / rows;
  uint8_t *near = w->height + 4 * (size_t)n;
  for (int i = 0; i < n; ++i) {
    near[i] = height[i];
    near[n + i] = (uint8_t)wv_min(height[i] + 1, HIGHEST);
    near[2 * n + i] = (uint8_t)wv_max(height[i] - 1, 0);
  }
  for (int k = 0; k < 3; ++k) {
    if (k > 0) // the search has the first ones already
      set_heights(s, heights_of(near + k * n, rows, cols, blockSide));
    price_shifts(s, shift, 0, w->cellBits + (ptrdiff_t)k * cells);
  }
  fit_surface(&w->bits, s, near, w->cellBits, rows, cols);
  find_lowest(height, near, &w->bits, rows, cols);
}

// the search over a whole tile

#define LOOKS_AGAIN 3   // at the cost when the heights have changed
#define SHIFT_BITS 40   // about what the shifts take in the header
#define HEIGHT_BITS 100 // and the shifts with the heights
#define WORTH 2e-3      // the part of the bits that lining up has to save

// What a search has found
typedef struct {
  double bits;
  double unmoved; // the bits with the bands where they came
  band_shift shift[MOST_BANDS];
  uint8_t *height;
} finding;

// Refines the shifts for the heights of a finding, and then the heights and the
// shifts in turns, while that saves enough
static void refine_in_turns(search *s, finding *f, height_work *w, int rows,
                            int cols, int turns) {
  const int blockSide = s->planes->rows / rows;
  const size_t n = (size_t)(rows * cols);
  uint8_t *kept = w->height + 3 * n;
  set_heights(s, heights_of(f->height, rows, cols, blockSide));
  f->bits = refine_shifts(s, f->shift, LOOKS_AGAIN);
  for (int i = 0; i < turns; ++i) {
    band_shift shift[MOST_BANDS];
    memcpy(shift, f->shift, sizeof(shift));
    memcpy(kept, f->height, n);
    refine_heights(s, f->height, shift, rows, cols, w);
    set_heights(s, heights_of(f->height, rows, cols, blockSide));
    const double bits = refine_shifts(s, shift, LOOKS_AGAIN);
    const double saved = f->bits - bits;
    if (saved <= 0) {
      memcpy(f->height, kept, n);
      return;
    }
    f->bits = bits;
    memcpy(f->shift, shift, sizeof(shift));
    if (saved < 1e-3 * bits)
      return;
  }
}

// Quarter i of some planes, or more of them when WV_SHIFT_LANES asks for it
static void take_quarter(plane_set *out, const plane_set *in, int i) {
  const int L = WV_SHIFT_LANES;
  const int rows = wv_max((in->rows / 2 + L - 1) / L, 1) * L;
  const int cols = wv_max((in->cols / 2 + L - 1) / L, 1) * L;
  const ptrdiff_t down = i / 2 * (in->rows - rows);
  const ptrdiff_t along = i % 2 * (in->cols - cols);
  *out = (plane_set){in->count, rows, cols, in->stride, {NULL}};
  for (int b = 0; b < in->count; ++b)
    out->plane[b] = in->plane[b] + down * in->stride + along;
}

// Finds the shifts of every quarter of the tile, at half the size. Those of the
// quarter whose bands are furthest apart replace the ones in shift, if these
// are not as far.
static int try_quarters(band_shift *shift, const pyramid *p) {
  const int bands = p->planes[0].count, count = p->count - 1;
  pyramid quarter = {.count = 0, .memory = NULL};
  for (int k = 0; k < count; ++k) {
    const search *whole = &p->search[k + 1];
    take_quarter(&quarter.planes[k], &p->planes[k + 1], 0);
    if (search_make(&quarter.search[k], &quarter.planes[k], whole->noise, 0,
                    whole->limit, 1) != WV_OK) {
      free_pyramid(&quarter);
      return WV_MEMORY;
    }
    set_heights(&quarter.search[k], ONE_HEIGHT);
    ++quarter.count;
  }
  for (int i = 0; i < 4; ++i) {
    band_shift found[MOST_BANDS] = {{0, 0}};
    for (int k = 0; k < count; ++k) {
      take_quarter(&quarter.planes[k], &p->planes[k + 1], i);
      set_planes(&quarter.search[k], &quarter.planes[k]);
    }
    refine_through_sizes(&quarter, found, count - 1, 0);
    center_shifts(found, bands);
    if (shift_range(found, bands) > shift_range(shift, bands))
      memcpy(shift, found, sizeof(found));
  }
  free_pyramid(&quarter);
  return WV_OK;
}

// One height for the whole tile
static void search_flat(finding *f, pyramid *p) {
  const int bands = p->planes[0].count;
  band_shift none[MOST_BANDS] = {{0, 0}};
  f->unmoved = price_shifts(&p->search[0], none, 0, NULL);
  memset(f->shift, 0, sizeof(f->shift));
  refine_through_sizes(p, f->shift, p->count - 1, 1);
  center_shifts(f->shift, bands);
  double_shifts(f->shift, bands);
  f->bits = refine_shifts(&p->search[0], f->shift, LOOKS);
  if (f->bits >= f->unmoved) {
    f->bits = f->unmoved;
    memset(f->shift, 0, sizeof(f->shift));
  }
  f->bits += SHIFT_BITS;
}

// A height for every block. It begins twice, with the shifts of search_flat and
// with those of a quarter, because in a tile with few clouds the ground may
// have ruled the first ones. At half the size it is seen whether each one is
// worth going on, and the best of all stays in best.
static int search_local(finding *best, pyramid *p, height_work *w, int rows,
                        int cols) {
  const int bands = p->planes[0].count;
  const size_t n = (size_t)(rows * cols);
  finding f[2];
  int good[2] = {0, 0};
  for (int i = 0; i < 2; ++i) {
    memcpy(f[i].shift, best->shift, sizeof(best->shift));
    center_shifts(f[i].shift, bands);
    halve_shifts(f[i].shift, bands);
    f[i].height = w->height + (size_t)(i + 1) * n;
  }
  if (try_quarters(f[1].shift, p) != WV_OK)
    return WV_MEMORY;
  for (int i = 0; i < 2; ++i) {
    if (largest_shift(f[i].shift, bands) == 0 ||
        (i == 1 && memcmp(f[0].shift, f[1].shift, sizeof(f[0].shift)) == 0))
      continue;
    f[i].unmoved = price_heights(w->cost, &p->search[1], f[i].shift, rows, cols,
                                 w->cellBits);
    pick_heights(f[i].height, w->cost, rows, cols);
    refine_in_turns(&p->search[1], &f[i], w, rows, cols, 1);
    good[i] = f[i].unmoved - f[i].bits > WORTH * f[i].unmoved;
  }
  if (good[0] && good[1] && fabs(f[0].bits - f[1].bits) > 1e-3 * f[0].unmoved)
    good[f[0].bits < f[1].bits] = 0; // the worse one is clearly worse
  for (int i = 0; i < 2; ++i) {
    if (!good[i])
      continue;
    double_shifts(f[i].shift, bands);
    refine_in_turns(&p->search[0], &f[i], w, rows, cols, 2);
    if (f[i].bits + HEIGHT_BITS < best->bits) {
      best->bits = f[i].bits + HEIGHT_BITS;
      memcpy(best->shift, f[i].shift, sizeof(best->shift));
      memcpy(best->height, f[i].height, n);
    }
  }
  return WV_OK;
}

// A floor for a caller that asks for no noise at all
static float noise_of(double noise) {
  return noise > 1e-3 ? (float)noise : 1e-3F;
}

int wve_find_shift(wv_tile *tile, int *found, const float *x, double noise) {
  const int rows = tile->paddedRows / 64, cols = tile->paddedCols / 64;
  const size_t blocks = (size_t)(rows * cols);
  const ptrdiff_t area = (ptrdiff_t)tile->paddedRows * tile->paddedCols;
  plane_set planes = {tile->bands,
                      tile->paddedRows,
                      tile->paddedCols,
                      tile->paddedCols,
                      {NULL}};
  pyramid p;
  height_work w;
  finding best;
  *found = 0;
  memset(tile->shift, 0, sizeof(tile->shift));
  memset(tile->cloudHeight, FLAT, blocks);
  for (int b = 0; b < tile->bands; ++b)
    planes.plane[b] = x + b * area;
  if (make_pyramid(&p, &planes, noise_of(noise), 0, 8 * 64, rows) != WV_OK)
    return WV_MEMORY;
  int e = make_height_work(&w, blocks, p.search[0].batches);
  if (e == WV_OK) {
    best.height = w.height;
    memset(best.height, FLAT, blocks);
    search_flat(&best, &p);
    if (rows > 1 && cols > 1)
      e = search_local(&best, &p, &w, rows, cols);
    *found = e == WV_OK && best.unmoved - best.bits > WORTH * best.unmoved;
    if (*found) {
      memcpy(tile->shift, best.shift, sizeof(tile->shift));
      memcpy(tile->cloudHeight, best.height, blocks);
    }
    free(w.cost);
  }
  free_pyramid(&p);
  return e;
}

// to the references

// The heights at size k, as means over the blocks of the tile. A block has 64
// samples a side at size 0 and 32 from then on, so each one of size 1 is a
// block of the tile and those of size k have 2^(k - 1) of them a side.
static void average_heights(uint8_t *out, const uint8_t *height, int cols,
                            int k, int outRows, int outCols) {
  const int side = k > 0 ? 1 << (k - 1) : 1, n = side * side;
  for (int i = 0; i < outRows * outCols; ++i) {
    const uint8_t *from =
        height + (i / outCols * cols + i % outCols) * (ptrdiff_t)side;
    int sum = n / 2;
    for (int j = 0; j < n; ++j)
      sum += from[j / side * cols + j % side];
    out[i] = (uint8_t)(sum / n);
  }
}

// The shifts at every size from the smallest one, or none when they do not pay.
// room has a byte for every block of the tile.
static void search_with_heights(pyramid *p, band_shift *shift,
                                const uint8_t *height, int cols,
                                uint8_t *room) {
  band_shift none[MOST_BANDS] = {{0, 0}};
  for (int k = p->count - 1; k >= 0; --k) {
    search *s = &p->search[k];
    const int blockSide = k > 0 ? 32 : 64;
    const int outRows = s->planes->rows / blockSide;
    const int outCols = s->planes->cols / blockSide;
    average_heights(room, height, cols, k, outRows, outCols);
    set_heights(s, heights_of(room, outRows, outCols, blockSide));
    if (k < p->count - 1)
      double_shifts(shift, s->planes->count);
    const double unmoved = price_shifts(s, none, 0, NULL);
    if (refine_shifts(s, shift, LOOKS) >= unmoved)
      memset(shift, 0, MOST_BANDS * sizeof(*shift));
  }
}

int wve_find_shift_to_refs(wv_tile *tile, const uint16_t *refPixels,
                           const float *x, double noise) {
  const int refs = tile->refs;
  const int rows = tile->paddedRows / 64, cols = tile->paddedCols / 64;
  const size_t area = (size_t)tile->paddedRows * (size_t)tile->paddedCols;
  const size_t samples = (size_t)refs * area;
  plane_set planes = {refs + tile->bands,
                      tile->paddedRows,
                      tile->paddedCols,
                      tile->paddedCols,
                      {NULL}};
  band_shift shift[MOST_BANDS] = {{0, 0}};
  pyramid p;
  float *still = malloc(samples * sizeof(*still) + (size_t)(rows * cols));
  if (still == NULL)
    return WV_MEMORY;
  for (size_t i = 0; i < samples; ++i)
    still[i] = (float)(refPixels[i] - 32768);
  for (int b = 0; b < planes.count; ++b)
    planes.plane[b] =
        b < refs ? still + (size_t)b * area : x + (size_t)(b - refs) * area;
  const int e = make_pyramid(&p, &planes, noise_of(noise), refs, 6 * 64, rows);
  if (e == WV_OK) {
    search_with_heights(&p, shift, tile->cloudHeight, cols,
                        (uint8_t *)(still + samples));
    memset(tile->shift, 0, sizeof(tile->shift));
    memcpy(tile->shift, shift + refs, (size_t)tile->bands * sizeof(*shift));
    free_pyramid(&p);
  }
  free(still);
  return e;
}
