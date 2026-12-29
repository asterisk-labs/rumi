// From components to pixels, the last step of a tile.
//
//   1. The band matrix makes the bands out of the components, and every band
//      gets its mean and its prediction.
//   2. The bands are shifted back. The encoder had shifted them, so that the
//      clouds matched in all of them.
//   3. The samples are rounded to pixels.
//
// wv_render, at the end, does the three in one pass over the tile. wv_mix is
// the first one and wv_unalign the second one, for the encoder.
//
// A shift is done in passes that move the samples by a part of a pixel. A pass
// goes from the last sample of an axis to the first,
// x[p] += a[p] (x[p - 1] - x[p + 1]), so x[p + 1] already has its new value and
// x[p - 1] still its old one. It is an all pass filter, which delays a signal
// and leaves its frequencies as large as they were. The weight a[p] comes from
// the height of the clouds at p. The first and the last sample stay.
//
// The tile goes from its bottom to its top in slices of 32 rows, and all the
// passes go together. Pass i runs i samples behind the first one, where the
// pass before it is done. Down the columns a pass takes whole rows where they
// are. Along the rows a slice is turned, so that its columns are side by side
// in memory, and it goes back turned again and already as pixels.

#include "clouds.h"
#include "common/simd.h"
#include "tile.h"

#include <string.h>

#define SLICE WV_SHIFT_LANES // rows

// What makes the bands. The samples of a damaged tile may not fit in 32 bits.
// Their sums wrap, so all the kernels give the same.
typedef struct {
  int components, bands;
  int lift;                   // a pixel of the prediction is 2^lift samples
  int32_t mean[WV_MAX_BANDS]; // samples
  int32_t weight[WV_MAX_BANDS][WV_MAX_BANDS]; // [band][component], in 2^-14
} band_matrix;

// What makes the pixels
typedef struct {
  int down;        // a pixel is 2^down samples
  int least, most; // pixels
} pixel_range;

// The passes along the rows of a slice. The columns that are not finished are
// in a ring, SLICE samples each. So are their weights, but when all the heights
// are the same there is one for every distance to the border.
typedef struct {
  int32_t *columns;
  const int16_t *weights;
  int mask; // columns in the ring less one, which is a power of two
  int flat;
  int length; // columns of the tile
  int passes;
} pass_chain;

WV_INLINE int32_t *find_column(const pass_chain *chain, int p) {
  return chain->columns + SLICE * (ptrdiff_t)(p & chain->mask);
}
WV_INLINE const int16_t *find_weights(const pass_chain *chain, int p) {
  return chain->weights +
         SLICE * (ptrdiff_t)(chain->flat ? wv_border_distance(p, chain->length)
                                         : p & chain->mask);
}

// A stride is what is between two rows, and out may be in when both have the
// same one. A count is a multiple of SLICE.
typedef struct {
  // n samples of every band. The planes of in, of prediction, which may be
  // NULL, and of out are a stride apart.
  void (*mix)(int32_t *out, size_t outStride, const int32_t *in, size_t stride,
              const int32_t *prediction, const band_matrix *matrix, size_t n);
  void (*pixels)(uint16_t *out, const int32_t *in, const pixel_range *range,
                 size_t n);
  // The weights of a pass from the heights. shift is that of wv_passes.
  void (*weigh)(int16_t *weights, const uint16_t *heights, int shift, int n);
  // One pass over n samples, whose neighbours are step away. The weights move
  // on by weightStep for every SLICE samples.
  void (*pass_row)(int32_t *samples, ptrdiff_t step, const int16_t *weights,
                   int weightStep, int n);
  // The first pass goes from column from to column to, and the others behind
  // it. pass_one is for a chain with only one.
  void (*pass_one)(const pass_chain *chain, int from, int to);
  void (*pass_all)(const pass_chain *chain, int from, int to);
  // Rows to columns
  void (*turn)(int32_t *out, size_t outStride, const int32_t *in, size_t stride,
               int rows, int cols);
  // 16 columns of SLICE samples to SLICE rows of pixels
  void (*turn_pixels)(uint16_t *out, size_t stride, const int32_t *in,
                      const pixel_range *range);
} kernels;

// The two kernels that run passes, for the plain step and for every vector one.
// Pass i is at sample x + i, and none of them touches the first and the last.
#define PASSES(PATH, TARGET, STEP) PASSES_(PATH, TARGET, STEP)
#define PASSES_(PATH, TARGET, STEP)                                            \
  TARGET static void pass_all_##PATH(const pass_chain *chain, int from,        \
                                     int to) {                                 \
    for (int x = from; x >= to; --x) {                                         \
      const int last = wv_min(chain->passes - 1, chain->length - 2 - x);       \
      for (int i = wv_max(0, 1 - x); i <= last; ++i)                           \
        STEP(find_column(chain, x + i), find_column(chain, x + i - 1),         \
             find_column(chain, x + i + 1), find_weights(chain, x + i));       \
    }                                                                          \
  }                                                                            \
  TARGET static void pass_row_##PATH(int32_t *samples, ptrdiff_t step,         \
                                     const int16_t *weights, int weightStep,   \
                                     int n) {                                  \
    for (int i = 0; i < n;                                                     \
         i += SLICE, samples += SLICE, weights += weightStep)                  \
      STEP(samples, samples - step, samples + step, weights);                  \
  }

// the plain kernels

// The prediction in samples. lift is under 0 when a sample is more than a
// pixel.
WV_INLINE int32_t lift_pixel(int32_t v, int lift) {
  return lift < 0
             ? wv_low32(((int64_t)v + ((int64_t)1 << (-lift - 1))) >> -lift)
             : (int32_t)((uint32_t)v << lift);
}

static void mix_plain(int32_t *out, size_t outStride, const int32_t *in,
                      size_t stride, const int32_t *prediction,
                      const band_matrix *matrix, size_t n) {
  int32_t component[WV_MAX_BANDS][SLICE]; // a copy, because out may be in
  for (size_t at = 0; at < n; at += SLICE) {
    for (int c = 0; c < matrix->components; ++c)
      memcpy(component[c], in + (size_t)c * stride + at, sizeof(component[c]));
    for (int b = 0; b < matrix->bands; ++b) {
      int32_t *band = out + (size_t)b * outStride + at;
      int64_t sum[SLICE] = {0};
      for (int c = 0; c < matrix->components; ++c)
        for (int i = 0; i < SLICE; ++i)
          sum[i] += (int64_t)matrix->weight[b][c] * component[c][i];
      for (int i = 0; i < SLICE; ++i)
        band[i] = wv_wrap_add(wv_low32((sum[i] + 8192) >> 14), matrix->mean[b]);
      for (int i = 0; i < SLICE && prediction != NULL; ++i)
        band[i] = wv_wrap_add(
            band[i], lift_pixel(prediction[(size_t)b * stride + at + (size_t)i],
                                matrix->lift));
    }
  }
}

static void pixels_plain(uint16_t *out, const int32_t *in,
                         const pixel_range *range, size_t n) {
  const int down = range->down;
  const int64_t half = down > 0 ? (int64_t)1 << (down - 1) : 0;
  for (size_t i = 0; i < n; ++i) {
    const int64_t v =
        down > 0 ? (in[i] + half) >> down : (int64_t)in[i] * (1 << -down);
    out[i] = (uint16_t)(v < range->least  ? range->least
                        : v > range->most ? range->most
                                          : v);
  }
}

// a b in 2^-15
WV_INLINE int32_t multiply(int32_t a, int32_t b) {
  return wv_low32(((int64_t)a * b + 16384) >> 15);
}

// A pass with the weight a moves the samples 2 a / (1 + a) pixels on along the
// axis. To move them 2 w pixels back it takes a = -w / (1 + w), and these are
// the first terms of its series, -w + w^2 - w^3 + w^4.
static void weigh_plain(int16_t *weights, const uint16_t *heights, int shift,
                        int n) {
  for (int i = 0; i < n; ++i) {
    const int32_t w = 2 * multiply(heights[i], shift);
    const int32_t square = multiply(w, w);
    weights[i] =
        (int16_t)(square - w - multiply(square, w) + multiply(square, square));
  }
}

WV_INLINE void step_plain(int32_t *x, const int32_t *before,
                          const int32_t *after, const int16_t *weights) {
  for (int i = 0; i < SLICE; ++i)
    x[i] = wv_wrap_add(x[i],
                       multiply(weights[i], wv_wrap_sub(before[i], after[i])));
}

PASSES(plain, , step_plain)

static void turn_plain(int32_t *out, size_t outStride, const int32_t *in,
                       size_t stride, int rows, int cols) {
  for (int y = 0; y < rows; ++y)
    for (int x = 0; x < cols; ++x)
      out[(size_t)x * outStride + (size_t)y] =
          in[(size_t)y * stride + (size_t)x];
}

static void turn_pixels_plain(uint16_t *out, size_t stride, const int32_t *in,
                              const pixel_range *range) {
  uint16_t column[SLICE];
  for (size_t x = 0; x < 16; ++x) {
    pixels_plain(column, in + x * SLICE, range, SLICE);
    for (size_t y = 0; y < SLICE; ++y)
      out[y * stride + x] = column[y];
  }
}

static const kernels plain = {mix_plain,      pixels_plain,     weigh_plain,
                              pass_row_plain, pass_all_plain,   pass_all_plain,
                              turn_plain,     turn_pixels_plain};

#define VEC_FILE "codecs/wavelet/decode/mix_vec.h"
#include "codecs/wavelet/vec_each.h"
VEC_PICK(pick, kernels, path, plain)

// the numbers of a tile

static band_matrix make_matrix(const wv_tile *tile) {
  band_matrix matrix = {.components = tile->components,
                        .bands = tile->bands,
                        .lift = wv_pixel_shift(tile)};
  for (int b = 0; b < tile->bands; ++b) {
    matrix.mean[b] = (int32_t)((uint32_t)tile->mean[b] << wv_mean_shift(tile));
    for (int c = 0; c < tile->components; ++c)
      matrix.weight[b][c] = tile->mix[c][b];
  }
  return matrix;
}

static pixel_range make_range(const wv_tile *tile) {
  return (pixel_range){wv_pixel_shift(tile), tile->minPixel, tile->maxPixel};
}

// the shift of a tile

// Everything that it takes to shift the bands back. The rings have room for the
// rows or columns that some pass still needs and for the ones of a new slice.
typedef struct {
  const kernels *kernels;
  wv_heights heights;
  int bands, rows, cols;
  wv_passes passes[WV_MAX_BANDS][2]; // down the columns, along the rows
  int most[2];                       // passes of any band
  // Slices that the way along the rows is behind the way down the columns,
  // because a slice waits until all the passes down are done with it
  int behind;
  int mask;                // of the rings, their length less one
  int32_t *columns;        // ring of the columns of a slice
  int16_t *weights;        // ring of weights, by rows on the way down and by
                           // columns on the way along
  int16_t *flatWeights;    // [band][axis][distance to the border], SLICE each
  uint16_t *rowHeights;    // ring of rows
  uint16_t *pairHeights;   // of wv_pair_heights
  uint16_t *columnHeights; // of all the columns of a slice
  uint16_t *page;          // the pixels of a slice
} shifter;

static size_t count_flat_weights(const shifter *s) {
  return (size_t)s->bands * 2 * (WV_FADE + 1) * SLICE;
}

// Cuts the work memory. Returns how much of it there is, and with base NULL
// that is all it does.
static size_t set_memory(shifter *s, uint8_t *base) {
  const size_t ring = (size_t)s->mask + 1, cols = (size_t)s->cols;
  wv_arena arena = {base, 0};
  s->columns = wv_arena_take(&arena, ring * SLICE * sizeof(*s->columns));
  s->weights = wv_arena_take(&arena, ring * cols * sizeof(*s->weights));
  s->flatWeights =
      wv_arena_take(&arena, count_flat_weights(s) * sizeof(*s->flatWeights));
  s->rowHeights = wv_arena_take(&arena, ring * cols * sizeof(*s->rowHeights));
  s->columnHeights =
      wv_arena_take(&arena, cols * SLICE * sizeof(*s->columnHeights));
  s->page = wv_arena_take(&arena, cols * SLICE * sizeof(*s->page));
  s->pairHeights = wv_arena_take(&arena, (size_t)s->heights.rows * cols *
                                             sizeof(*s->pairHeights));
  return arena.used;
}

// Everything but the memory
static shifter plan_shift(const wv_tile *tile) {
  shifter s = {.kernels = pick(),
               .heights = wv_cloud_heights(tile),
               .bands = tile->bands,
               .rows = tile->paddedRows,
               .cols = tile->paddedCols};
  int ring = SLICE;
  for (int b = 0; b < tile->bands; ++b)
    for (int axis = 0; axis < 2; ++axis) {
      s.passes[b][axis] = wv_shift_passes(tile->shift[b][axis], s.heights.top);
      s.most[axis] = wv_max(s.most[axis], s.passes[b][axis].count);
    }
  // the row above a finished slice still needs the first row of the slice
  s.behind = s.most[0] > 0 ? s.most[0] / SLICE + 1 : 0;
  while (ring < wv_max(s.most[0], s.most[1]) + SLICE)
    ring *= 2;
  s.mask = ring - 1;
  return s;
}

// The weights when all the heights are the same. Then they only depend on the
// distance to the border.
static void set_flat_weights(const shifter *s) {
  int16_t *out = s->flatWeights;
  for (int b = 0; b < s->bands; ++b)
    for (int axis = 0; axis < 2; ++axis)
      for (int p = 0; p <= WV_FADE; ++p, out += SLICE) {
        uint16_t height[SLICE];
        for (int i = 0; i < SLICE; ++i)
          height[i] = (uint16_t)(4096 * s->heights.top);
        wv_fade_heights(height, p, 2 * WV_FADE + 2, SLICE);
        s->kernels->weigh(out, height, s->passes[b][axis].shift, SLICE);
      }
}

static shifter start_shift(const wv_tile *tile, void *work) {
  shifter s = plan_shift(tile);
  set_memory(&s, wv_aligned(work));
  if (s.heights.flat)
    set_flat_weights(&s);
  else if (s.most[1] > 0)
    wv_pair_heights(s.pairHeights, &s.heights);
  return s;
}

static const int16_t *find_flat_weights(const shifter *s, int band, int axis) {
  return s->flatWeights + (size_t)(2 * band + axis) * (WV_FADE + 1) * SLICE;
}

// The weights of row y on the way down
static const int16_t *find_row_weights(const shifter *s, int band, int y) {
  return s->heights.flat ? find_flat_weights(s, band, 0) +
                               SLICE * wv_border_distance(y, s->rows)
                         : s->weights + (ptrdiff_t)(y & s->mask) * s->cols;
}

static void set_row_weights(const shifter *s, int band, int y) {
  const ptrdiff_t at = (ptrdiff_t)(y & s->mask) * s->cols;
  if (!s->heights.flat && y > 0 && y < s->rows - 1)
    s->kernels->weigh(s->weights + at, s->rowHeights + at,
                      s->passes[band][0].shift, s->cols);
}

// The passes of a band down the columns, when the slice from row top on is new.
// The first pass goes down to the row after top, because it needs the one
// before. In the slice at the top of the tile all of them finish.
static void shift_down(const shifter *s, int32_t *plane, int band, int top) {
  const int passes = s->passes[band][0].count;
  const int from = wv_min(top + SLICE, s->rows - 2);
  const int to = top > 0 ? top + 1 : 2 - passes;
  for (int y = from + 1; y < from + passes; ++y)
    set_row_weights(s, band, y);
  for (int y = from; y >= to; --y) {
    const int last = wv_min(passes - 1, s->rows - 2 - y);
    set_row_weights(s, band, y);
    for (int i = wv_max(0, 1 - y); i <= last; ++i)
      s->kernels->pass_row(plane + (ptrdiff_t)(y + i) * s->cols, s->cols,
                           find_row_weights(s, band, y + i),
                           s->heights.flat ? 0 : SLICE, s->cols);
  }
}

// The same for all the bands. samples has the planes of the tile.
static void shift_slice_down(const shifter *s, int32_t *samples, int top) {
  if (s->most[0] == 0 || top < 0)
    return;
  for (int y = top; y < top + SLICE && !s->heights.flat; ++y)
    wv_row_heights(s->rowHeights + (ptrdiff_t)(y & s->mask) * s->cols,
                   &s->heights, y, s->rows);
  for (int b = 0; b < s->bands; ++b)
    if (s->passes[b][0].count > 0)
      shift_down(s, samples + (size_t)b * (size_t)s->rows * (size_t)s->cols, b,
                 top);
}

// The heights that shift_along needs for the slice from row top on
static void set_column_heights(const shifter *s, int top) {
  if (s->most[1] > 0 && !s->heights.flat)
    wv_column_heights(s->columnHeights, s->pairHeights, &s->heights, top);
}

// The passes of a band along the rows of a slice, from the last column to the
// first and 16 new ones at a time. The columns that all the passes are done
// with leave the ring. With a page they go there as pixels, and with NULL back
// to rows.
static void shift_along(const shifter *s, int32_t *rows, int band,
                        uint16_t *page, const pixel_range *range) {
  const wv_passes passes = s->passes[band][1];
  const size_t cols = (size_t)s->cols;
  const pass_chain chain = {
      .columns = s->columns,
      .weights = s->heights.flat ? find_flat_weights(s, band, 1) : s->weights,
      .mask = s->mask,
      .flat = s->heights.flat,
      .length = s->cols,
      .passes = passes.count};
  int written = s->cols; // the columns from here on have left the ring
  for (int x = s->cols - 16; x >= 0; x -= 16) {
    const int from = wv_min(x + 16, s->cols - 2);
    const int to = x > 0 ? x + 1 : 2 - passes.count;
    const int done = x > 0 ? x + passes.count : 0; // after all the passes
    s->kernels->turn(find_column(&chain, x), SLICE, rows + x, cols, SLICE, 16);
    for (int p = wv_max(to, 1); p <= from && !s->heights.flat; ++p)
      s->kernels->weigh(s->weights + (p & s->mask) * SLICE,
                        s->columnHeights + (ptrdiff_t)p * SLICE, passes.shift,
                        SLICE);
    if (passes.count == 1)
      s->kernels->pass_one(&chain, from, to);
    else
      s->kernels->pass_all(&chain, from, to);
    for (; written - 16 >= done; written -= 16) {
      const int32_t *columns = find_column(&chain, written - 16);
      if (page != NULL)
        s->kernels->turn_pixels(page + written - 16, cols, columns, range);
      else
        s->kernels->turn(rows + written - 16, cols, columns, SLICE, 16, SLICE);
    }
  }
}

// what the decoder and the encoder call

// Without a shift a row of every band is enough.
size_t wv_render_work(const wv_tile *tile) {
  size_t n = (size_t)tile->bands * (size_t)tile->paddedCols * sizeof(int32_t);
  if (tile->aligned) {
    shifter s = plan_shift(tile);
    n = wv_max_size(n, set_memory(&s, NULL));
  }
  return WV_ALIGN + n;
}

void wv_mix(int32_t *samples, const wv_tile *tile, const int32_t *prediction) {
  const size_t plane = (size_t)tile->paddedRows * (size_t)tile->paddedCols;
  const band_matrix matrix = make_matrix(tile);
  pick()->mix(samples, plane, samples, plane, prediction, &matrix, plane);
}

void wv_unalign(int32_t *samples, const wv_tile *tile, void *work) {
  const size_t cols = (size_t)tile->paddedCols;
  const size_t plane = (size_t)tile->paddedRows * cols;
  const shifter s = start_shift(tile, work);
  const int behind = s.behind * SLICE;
  for (int top = s.rows - SLICE; top + behind >= 0; top -= SLICE) {
    shift_slice_down(&s, samples, top);
    if (top + behind >= s.rows)
      continue;
    set_column_heights(&s, top + behind);
    for (int b = 0; b < s.bands; ++b)
      if (s.passes[b][1].count > 0)
        shift_along(&s,
                    samples + (size_t)b * plane + (size_t)(top + behind) * cols,
                    b, NULL, NULL);
  }
}

// the pixels of a tile

typedef struct {
  const kernels *kernels;
  const wv_tile *tile;
  const wv_view *dst;
  const int32_t *prediction;
  pixel_range range;
  band_matrix matrix;
} output;

static uint16_t *find_row(const output *to, int band, int y) {
  return to->dst->band[band] + (size_t)y * to->dst->stride;
}

// Row y of all the bands. The one of band b goes to out + b outStride.
static void mix_row(const output *to, int32_t *out, size_t outStride,
                    const int32_t *samples, int y) {
  const size_t cols = (size_t)to->tile->paddedCols, at = (size_t)y * cols;
  to->kernels->mix(
      out, outStride, samples + at, (size_t)to->tile->paddedRows * cols,
      to->prediction ? to->prediction + at : NULL, &to->matrix, cols);
}

// n pixels of a row. The samples of a row go on in the padding, so the last
// block is there as a whole.
static void write_row(const output *to, uint16_t *out, const int32_t *samples,
                      size_t n) {
  const size_t whole = n / SLICE * SLICE;
  to->kernels->pixels(out, samples, &to->range, whole);
  if (whole < n) {
    uint16_t last[SLICE];
    to->kernels->pixels(last, samples + whole, &to->range, SLICE);
    memcpy(out + whole, last, (n - whole) * sizeof(*last));
  }
}

// Without a shift every row goes to its pixels at once, so its samples stay in
// the nearest cache.
static void render_rows(const output *to, const int32_t *samples, void *work) {
  const size_t cols = (size_t)to->tile->paddedCols;
  int32_t *row = wv_aligned(work);
  for (int y = 0; y < to->tile->rows; ++y) {
    mix_row(to, row, cols, samples, y);
    for (int b = 0; b < to->tile->bands; ++b)
      write_row(to, find_row(to, b, y), row + (size_t)b * cols,
                (size_t)to->tile->cols);
  }
}

// The slice from row top on, which was already shifted down the columns
static void render_slice(const output *to, const shifter *s, int32_t *samples,
                         int top) {
  const size_t cols = (size_t)s->cols, plane = (size_t)s->rows * cols;
  const int rows = wv_min(to->tile->rows - top, SLICE);
  set_column_heights(s, top);
  for (int b = 0; b < s->bands; ++b) {
    int32_t *in = samples + (size_t)b * plane + (size_t)top * cols;
    if (s->passes[b][1].count > 0)
      shift_along(s, in, b, s->page, &to->range);
    else
      to->kernels->pixels(s->page, in, &to->range, SLICE * cols);
    for (int y = 0; y < rows; ++y)
      memcpy(find_row(to, b, top + y), s->page + (size_t)y * cols,
             (size_t)to->tile->cols * sizeof(*s->page));
  }
}

void wv_render(const wv_view *dst, int32_t *samples, const wv_tile *tile,
               const int32_t *prediction, void *work) {
  const size_t cols = (size_t)tile->paddedCols;
  const size_t plane = (size_t)tile->paddedRows * cols;
  const output to = {pick(),           tile, dst, prediction, make_range(tile),
                     make_matrix(tile)};
  if (!tile->aligned) {
    render_rows(&to, samples, work);
    return;
  }
  const shifter s = start_shift(tile, work);
  const int behind = s.behind * SLICE;
  for (int top = s.rows - SLICE; top + behind >= 0; top -= SLICE) {
    for (int y = top; y < top + SLICE && top >= 0; ++y)
      mix_row(&to, samples + (size_t)y * cols, plane, samples, y);
    shift_slice_down(&s, samples, top);
    if (top + behind < s.rows)
      render_slice(&to, &s, samples, top + behind);
  }
}
