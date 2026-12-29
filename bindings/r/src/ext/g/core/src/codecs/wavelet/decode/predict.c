// What the references of a tile say of its bands. wv_predict, at the end, does
// it in two steps.
//
// First every reference goes to the grid of the tile, whose pixels may be up to
// six times larger. There a pixel is a mean of the pixels around its center,
// with weights that fall in a straight line to both sides, a triangle twice as
// wide as the pixel. This is wv_ref_reduce, which the encoder also calls alone.
//
// Then a pixel of a band is a weighted sum over all the references, of the
// window x window pixels around the same point of each of them.

#include "common/simd.h"
#include "tile.h"

#include <string.h>

#define MOST_TAPS (2 * WV_MAX_REPEAT) // pixels of a reference in a triangle
#define MOST_WINDOW 5
#define MOST_WIDTH (WV_MAX_TILE_SIDE + MOST_WINDOW - 1) // of a reduced row
// Values of the tensor that a reduced row looks at
#define MOST_VALUES ((MOST_WIDTH + 2) * WV_MAX_REPEAT)

typedef struct {
  // n values of (half + the sum of weight[j] row[j]) >> shift. The number of
  // rows is even, the weights are under 2^15 and the sums stay in 32 bits.
  void (*sum)(int32_t *out, const uint16_t *const *row, const int32_t *weight,
              int rows, int n, int32_t half, int shift);
} kernels;

static void sum_plain(int32_t *out, const uint16_t *const *row,
                      const int32_t *weight, int rows, int n, int32_t half,
                      int shift) {
  for (int x = 0; x < n; ++x)
    out[x] = half;
  for (int j = 0; j < rows; ++j)
    for (int x = 0; x < n; ++x)
      out[x] += weight[j] * row[j][x];
  for (int x = 0; x < n; ++x)
    out[x] >>= shift;
}

static const kernels plain = {sum_plain};

#define VEC_FILE "codecs/wavelet/decode/predict_vec.h"
#include "codecs/wavelet/vec_each.h"
VEC_PICK(pick, kernels, path, plain)

// a reference on the grid of the tile

// The pixels of the reference under the triangle of pixel 0 of the tile, along
// one axis. Those of the next pixel are ratio further. The weights add up to
// 2 ratio^2.
typedef struct {
  int first, taps;
  int32_t weight[MOST_TAPS];
} triangle;

// center is in halves of a pixel of the reference, as in wv_ref.
static triangle make_triangle(int center, int ratio) {
  triangle t = {0, 0, {0}};
  for (int i = center / 2 - ratio - 1; i <= center / 2 + ratio + 1; ++i) {
    const int distance = 2 * i > center ? 2 * i - center : center - 2 * i;
    if (distance >= 2 * ratio)
      continue;
    t.first = t.taps ? t.first : i;
    t.weight[t.taps++] = 2 * ratio - distance;
  }
  return t;
}

// The value of the tensor where pixel i of a reference begins
static int find_start(const wv_ref *ref, int axis, int i) {
  return wv_max(i * ref->repeat - ref->offset[axis], 0);
}

// What the rows of a reduced reference have in common
typedef struct {
  const wv_ref *ref;
  triangle down, across;
  int firstValue, values; // of a row of the tensor, those that count
  // Pixels inside to insideEnd - 1 only look at pixels of the reference that
  // are there and begin a whole number of repeats apart. The others are done
  // one by one.
  int inside, insideEnd;
} plan;

static plan make_plan(const wv_ref *ref, int cols) {
  plan p = {.ref = ref,
            .down = make_triangle(ref->center[0], ref->ratio),
            .across = make_triangle(ref->center[1], ref->ratio)};
  const int first = p.across.first;
  const int last = first + (cols - 1) * ref->ratio + p.across.taps - 1;
  int left = first, right = last;
  if (first < 0) // the mirror looks at pixels 0 to -1 - first
    right = wv_max(right, -1 - first);
  if (last >= ref->cols)
    left = wv_min(left, 2 * ref->cols - 1 - last);
  p.firstValue = find_start(ref, 1, wv_max(left, 0));
  p.values =
      find_start(ref, 1, wv_min(right, ref->cols - 1)) - p.firstValue + 1;
  // when offset cuts pixel 0, it begins less than a repeat before pixel 1
  const int least = ref->offset[1] > 0 ? 1 : 0;
  while (p.inside < cols && first + p.inside * ref->ratio < least)
    ++p.inside;
  p.insideEnd = cols;
  while (p.insideEnd > p.inside &&
         first + (p.insideEnd - 1) * ref->ratio + p.across.taps > ref->cols)
    --p.insideEnd;
  return p;
}

// Pixels x to end - 1 of a row. The first sum of pixel 0 would be sums[at], and
// at may be under 0. repeat sums belong to a pixel of the reference, and all is
// what the weights of both axes add up to.
static inline void reduce_inside(uint16_t *out, const int32_t *sums, int at,
                                 int x, int end, const int32_t *weight,
                                 int taps, int ratio, int repeat,
                                 uint32_t all) {
  for (; x < end; ++x) {
    const int32_t *in = sums + (at + x * ratio * repeat);
    uint32_t v = all / 2;
    for (int i = 0; i < taps; ++i)
      v += (uint32_t)weight[i] * (uint32_t)in[i * repeat];
    out[x] = (uint16_t)(v / all);
  }
}

// Pixel x of a row, with the reference mirrored at its borders
static uint16_t reduce_pixel(const int32_t *sums, int x, const plan *p,
                             uint32_t all) {
  uint32_t v = all / 2;
  for (int i = 0; i < p->across.taps; ++i) {
    const int at =
        wv_mirror(p->across.first + x * p->ref->ratio + i, p->ref->cols);
    v += (uint32_t)p->across.weight[i] *
         (uint32_t)sums[find_start(p->ref, 1, at) - p->firstValue];
  }
  return (uint16_t)(v / all);
}

// Row y of a reduced reference, cols pixels. First the rows of the tensor under
// the triangle are added up, to one sum for every value, and then the sums
// along the row.
static void reduce_row(uint16_t *out, const plan *p, int y, int cols,
                       int32_t *sums) {
  const wv_ref *ref = p->ref;
  const int ratio = ref->ratio, repeat = ref->repeat;
  const uint32_t all = 4u * (uint32_t)(ratio * ratio * ratio * ratio);
  const int at = p->across.first * repeat - ref->offset[1] - p->firstValue;
  const uint16_t *row[MOST_TAPS];
  for (int i = 0; i < MOST_TAPS; ++i) {
    const int from = wv_mirror(p->down.first + y * ratio + i, ref->rows);
    row[i] = ref->pixels + (size_t)find_start(ref, 0, from) * ref->stride +
             p->firstValue;
  }
  pick()->sum(sums, row, p->down.weight, (p->down.taps + 1) / 2 * 2, p->values,
              0, 0);
  for (int x = 0; x < p->inside; ++x)
    out[x] = reduce_pixel(sums, x, p, all);
  // Bands of 10 m on a grid of 20 m have these numbers. As constants they let
  // the compiler make a loop of its own for them.
  if (ratio == 2 && repeat == 1 && p->across.taps == 4)
    reduce_inside(out, sums, at, p->inside, p->insideEnd, p->across.weight, 4,
                  2, 1, 64);
  else
    reduce_inside(out, sums, at, p->inside, p->insideEnd, p->across.weight,
                  p->across.taps, ratio, repeat, all);
  for (int x = p->insideEnd; x < cols; ++x)
    out[x] = reduce_pixel(sums, x, p, all);
}

void wv_ref_reduce(uint16_t *out, size_t stride, int rows, int cols,
                   const wv_ref *ref, void *work) {
  const plan p = make_plan(ref, cols);
  for (int y = 0; y < rows; ++y)
    reduce_row(out + (size_t)y * stride, &p, y, cols, work);
}

// the prediction

// A reduced reference while the tile goes down its rows. It is larger than the
// tile by what the window reaches over each border, and pixel 0 is the first of
// those. Its last rows are in a ring, as many as the window has.
typedef struct {
  wv_ref ref;
  plan plan;
  uint16_t *ring;
} reduced;

static void add_row(const reduced *from, int window, int y, int cols, int width,
                    int32_t *sums) {
  uint16_t *row = from->ring + (size_t)(y % window) * (size_t)width;
  reduce_row(row, &from->plan, y, cols, sums);
  for (int x = cols; x < width; ++x) // the padding goes on like the last column
    row[x] = row[cols - 1];
}

// The sums of a row, and the ring of every reference
size_t wv_predict_work(void) {
  return MOST_VALUES * sizeof(int32_t) +
         WV_MAX_REFS * MOST_WINDOW * MOST_WIDTH * sizeof(uint16_t);
}

void wv_predict(int32_t *prediction, const wv_tile *tile, const wv_ref *ref,
                void *work) {
  const int window = tile->window, reach = window / 2;
  const int pixels = window * window, inputs = tile->refs * pixels;
  const int cols = tile->cols + 2 * reach, width = tile->paddedCols + 2 * reach;
  const size_t paddedCols = (size_t)tile->paddedCols;
  const size_t plane = (size_t)tile->paddedRows * paddedCols;
  const kernels *best = pick();
  int32_t *sums = work;
  uint16_t *rings = (uint16_t *)(sums + MOST_VALUES);
  const uint16_t *input[WV_MAX_REFS * WV_MAX_WINDOW_PIXELS + 1];
  reduced from[WV_MAX_REFS];
  for (int r = 0; r < tile->refs; ++r) {
    from[r].ref = ref[r];
    for (int axis = 0; axis < 2; ++axis)
      from[r].ref.center[axis] -= 2 * reach * ref[r].ratio;
    from[r].plan = make_plan(&from[r].ref, cols);
    from[r].ring = rings + (size_t)(r * window) * (size_t)width;
    for (int y = 0; y < window - 1; ++y)
      add_row(&from[r], window, y, cols, width, sums);
  }
  input[inputs] = rings; // has a weight of 0 and makes their number even
  for (int y = 0; y < tile->rows; ++y) {
    for (int r = 0; r < tile->refs; ++r) {
      add_row(&from[r], window, y + window - 1, cols, width, sums);
      for (int i = 0; i < pixels; ++i)
        input[r * pixels + i] =
            from[r].ring + (size_t)((y + i / window) % window) * (size_t)width +
            i % window;
    }
    for (int b = 0; b < tile->bands; ++b) {
      int32_t *out = prediction + (size_t)b * plane + (size_t)y * paddedCols;
      best->sum(out, input, tile->refWeights[b], (inputs + 1) / 2 * 2,
                tile->paddedCols, 1 << (WV_REF_WEIGHT_BITS - 1),
                WV_REF_WEIGHT_BITS);
      for (int x = tile->cols; x < tile->paddedCols; ++x)
        out[x] = out[tile->cols - 1];
    }
  }
  // the padding under the tile goes on like its last row
  for (int b = 0; b < tile->bands; ++b, prediction += plane)
    for (int y = tile->rows; y < tile->paddedRows; ++y)
      memcpy(prediction + (size_t)y * paddedCols,
             prediction + (size_t)(tile->rows - 1) * paddedCols,
             paddedCols * sizeof(*prediction));
}
