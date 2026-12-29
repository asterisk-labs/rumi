// The inverse of the 10/18 wavelet, for one component and one depth. It joins
// the low band and the subbands HL, LH and HH into samples with twice the rows
// and twice the columns.
//
// wv_wave_up, at the end, goes row by row. Row y of the subbands gives rows 2 y
// and 2 y + 1 in two passes. The first one goes down the columns, the low band
// with LH to the left half of both rows, and HL with HH to the right half. The
// second one goes along the rows, where the left half has the low samples and
// the right half the high ones.
//
// In both of them two samples come from nine low inputs and five high ones.
// Outside the border the inputs are mirrored, and the high ones change sign.

#include "synth.h"

#define REACH 4      // low inputs at each side of the middle one
#define HIGH_REACH 2 // and high ones
#define LOWS (2 * REACH + 1)
#define HIGHS (2 * HIGH_REACH + 1)
#define INPUTS (LOWS + HIGHS)
#define PAIRS (INPUTS / 2)

// The taps have this many bits after the point.
#define TAP_BITS 15
#define ONE (1 << TAP_BITS)
#define HALF (1 << (TAP_BITS - 1))

// Of the odd sample, for depth 0 and for the others. The low ones add up to
// ONE. The high ones count with the other sign.
static const int16_t low_taps[2][LOWS] = {
    {133, -876, 1390, -3478, 28383, 8507, -1080, -213, 2},
    {40, -411, 1245, -4383, 30245, 6484, -257, -208, 13}};
static const int16_t high_taps[2][HIGHS] = {{1904, -6574, 24510, 2966, -27},
                                            {1177, -5085, 24682, 3875, -375}};

// The taps of the even sample are those of the odd one in reverse, and the high
// ones have the other sign. So the sum of both samples and their difference
// need one product for every two inputs at the same distance from the middle.
// The vectors use that. In their lists entry 0 is for the middle input, 1 to 4
// for the low pairs and 5 and 6 for the high ones.
typedef struct {
  int32_t even[INPUTS], odd[INPUTS]; // the low inputs and then the high ones
  int32_t sum[PAIRS], difference[PAIRS];
  int32_t narrowSum[PAIRS]; // sum when the middle low input is taken off
} taps;

// Where the inputs of a row are. Down the columns each one is another row.
// Along a row they are all the same row, each one a sample further.
typedef struct {
  const int32_t *low[LOWS], *high[HIGHS];
  int32_t sign[HIGHS]; // -1 for a high input that a border turned, or else 1
  int mirrored;        // one of the signs is -1
  int hasHigh;         // 0 when all the high inputs are 0
} inputs;

// How the products of a row are added up, which depends on how large its inputs
// can be.
enum {
  // In 32 bits, without the middle low input. The low taps add up to ONE, so
  // when it is taken off every low input the result only loses that input,
  // which goes back at the end. What is left is small where the image is
  // smooth.
  NARROW,
  WIDE, // in 64 bits, for inputs under 2^30, so two of them add up in 32 bits
  ANY   // in plain C
};

typedef struct {
  // Two rows of cols samples, each one from the inputs above and below
  void (*down)(int32_t *even, int32_t *odd, const inputs *in, int cols,
               const taps *t, int sums);
  // One row of 2 cols samples from the inputs at both sides
  void (*across)(int32_t *dst, const inputs *in, int cols, const taps *t,
                 int sums);
  // The smallest and the largest of n samples
  void (*range)(int32_t range[2], const int32_t *v, int n);
  int lanes; // cols has to be a multiple of it
} kernels;

static void set_taps(taps *t, int finest) {
  const int16_t *low = low_taps[finest ? 0 : 1];
  const int16_t *high = high_taps[finest ? 0 : 1];
  for (int i = 0; i < LOWS; ++i) {
    t->even[i] = low[LOWS - 1 - i];
    t->odd[i] = low[i];
  }
  for (int i = 0; i < HIGHS; ++i) {
    t->even[LOWS + i] = high[HIGHS - 1 - i];
    t->odd[LOWS + i] = -high[i];
  }
  const int32_t *l = t->even + REACH, *h = t->even + LOWS + HIGH_REACH;
  t->sum[0] = 2 * l[0];
  t->difference[0] = 2 * h[0];
  for (int i = 1; i <= REACH; ++i) {
    t->sum[i] = l[i] + l[-i];
    t->difference[i] = l[i] - l[-i];
  }
  for (int i = 1; i <= HIGH_REACH; ++i) {
    t->sum[REACH + i] = h[i] - h[-i];
    t->difference[REACH + i] = h[i] + h[-i];
  }
  for (int i = 0; i < PAIRS; ++i)
    t->narrowSum[i] = t->sum[i];
  t->narrowSum[0] -= 2 * ONE;
}

// the kernels

// The two samples whose middle inputs are at x
static void join_plain(int32_t *even, int32_t *odd, const inputs *in, int x,
                       const taps *t) {
  int64_t e = HALF, o = HALF;
  for (int i = 0; i < LOWS; ++i) {
    e += (int64_t)t->even[i] * in->low[i][x];
    o += (int64_t)t->odd[i] * in->low[i][x];
  }
  for (int i = 0; i < HIGHS; ++i) {
    e += (int64_t)t->even[LOWS + i] * in->sign[i] * in->high[i][x];
    o += (int64_t)t->odd[LOWS + i] * in->sign[i] * in->high[i][x];
  }
  *even = wv_low32(e >> TAP_BITS);
  *odd = wv_low32(o >> TAP_BITS);
}

static void down_plain(int32_t *even, int32_t *odd, const inputs *in, int cols,
                       const taps *t, int sums) {
  (void)sums;
  for (int x = 0; x < cols; ++x)
    join_plain(even + x, odd + x, in, x, t);
}

static void across_plain(int32_t *dst, const inputs *in, int cols,
                         const taps *t, int sums) {
  (void)sums;
  for (int x = 0; x < cols; ++x)
    join_plain(dst + 2 * x, dst + 2 * x + 1, in, x, t);
}

static void range_plain(int32_t range[2], const int32_t *v, int n) {
  range[0] = range[1] = v[0];
  for (int i = 1; i < n; ++i) {
    range[0] = v[i] < range[0] ? v[i] : range[0];
    range[1] = v[i] > range[1] ? v[i] : range[1];
  }
}

static const kernels plain = {down_plain, across_plain, range_plain, 1};

#define VEC_FILE "codecs/wavelet/decode/wave_vec.h"
#include "codecs/wavelet/vec_each.h"
VEC_PICK(pick, kernels, path, plain)

// how large the inputs of a row can be

// Sums of absolute taps. The narrow ones are for twice a sample, which is what
// the vectors add up, and leave the middle low tap out.
typedef struct {
  int64_t low, high, narrowLow, narrowHigh;
} tap_weights;

// The low inputs are at most top away from 0 and at most spread away from each
// other, and the high ones at most peak away from 0.
typedef struct {
  int64_t spread, top, peak;
} bounds;

static int64_t find_larger(int64_t a, int64_t b) { return a > b ? a : b; }

static int64_t sum_absolute(const int32_t *t, int n) {
  int64_t sum = 0;
  for (int i = 0; i < n; ++i)
    sum += wv_abs(t[i]);
  return sum;
}

static tap_weights weigh_taps(const taps *t) {
  const int64_t low = sum_absolute(t->even, LOWS);
  const int64_t high = sum_absolute(t->even + LOWS, HIGHS);
  return (tap_weights){low, high, 2 * (low - (int64_t)wv_abs(t->even[REACH])),
                       2 * high};
}

static int choose_sums(const tap_weights *weights, const bounds *b) {
  const int64_t top = find_larger(b->top, b->peak);
  const int64_t sum =
      weights->narrowLow * b->spread + weights->narrowHigh * b->peak;
  if (top <= INT32_MAX && sum < INT32_MAX - ONE)
    return NARROW;
  return top < 1 << 30 ? WIDE : ANY;
}

// The largest sample that inputs up to low and high can make
static int64_t bound_output(const tap_weights *weights, int64_t low,
                            int64_t high) {
  return (weights->low * low + weights->high * high) / ONE + 1;
}

// The bounds along a row, from those of its left and its right half in the
// first pass. Two low inputs are as far apart as the inputs that made them.
static bounds bound_second_pass(const tap_weights *weights, const bounds *left,
                                const bounds *right) {
  return (bounds){.spread =
                      bound_output(weights, left->spread, 2 * left->peak) + 1,
                  .top = bound_output(weights, left->top, left->peak),
                  .peak = bound_output(weights, right->top, right->peak)};
}

// The largest sample in the slices that have rows y - reach to y + reach
static int64_t find_peak(const uint32_t *peak, int sliceRows, int y, int rows,
                         int reach) {
  const int first = wv_max(y - reach, 0), last = wv_min(y + reach, rows - 1);
  int64_t most = 0;
  for (int i = first / sliceRows; i <= last / sliceRows; ++i)
    most = find_larger(most, peak[i]);
  return most;
}

// The bounds of the first pass for the left and the right half of row y. range
// has the smallest and the largest sample of every row of the low band.
static void bound_first_pass(bounds half[2], const int32_t (*range)[2],
                             const uint32_t *const peak[3], int sliceRows,
                             int y, int rows) {
  const int first = wv_max(y - REACH, 0), last = wv_min(y + REACH, rows - 1);
  const int64_t highTop = find_peak(peak[0], sliceRows, y, rows, REACH);
  int32_t least = range[first][0], most = range[first][1];
  for (int i = first + 1; i <= last; ++i) {
    least = range[i][0] < least ? range[i][0] : least;
    most = range[i][1] > most ? range[i][1] : most;
  }
  half[0] =
      (bounds){.spread = (int64_t)most - least,
               .top = find_larger(wv_abs(least), wv_abs(most)),
               .peak = find_peak(peak[1], sliceRows, y, rows, HIGH_REACH)};
  half[1] =
      (bounds){.spread = 2 * highTop,
               .top = highTop,
               .peak = find_peak(peak[2], sliceRows, y, rows, HIGH_REACH)};
}

// the inputs of a row

// The inputs around number i of n. Neighbours are step samples apart, a row or
// one sample.
static void set_inputs(inputs *in, const int32_t *low, const int32_t *high,
                       int i, int n, size_t step) {
  in->mirrored = 0;
  for (int k = 0; k < LOWS; ++k)
    in->low[k] = low + (size_t)wv_mirror(i + k - REACH, n) * step;
  for (int k = 0; k < HIGHS; ++k) {
    const int at = wv_mirror_signed(i + k - HIGH_REACH, n, &in->sign[k]);
    in->high[k] = high + (size_t)at * step;
    in->mirrored |= in->sign[k] < 0;
  }
}

// From row y - 1 to row y. Away from the borders every input moves by a row.
static void move_inputs(inputs *in, const int32_t *low, const int32_t *high,
                        int y, int rows, int cols) {
  if (y <= REACH || y + REACH >= rows) {
    set_inputs(in, low, high, y, rows, (size_t)cols);
    return;
  }
  for (int k = 0; k < LOWS; ++k)
    in->low[k] += cols;
  for (int k = 0; k < HIGHS; ++k)
    in->high[k] += cols;
}

// Along a row. The samples beyond its ends are there, so nothing is mirrored,
// and x counts from the first sample of the row.
static void set_row_inputs(inputs *in, const int32_t *low,
                           const int32_t *high) {
  in->mirrored = 0;
  for (int k = 0; k < LOWS; ++k)
    in->low[k] = low + (k - REACH);
  for (int k = 0; k < HIGHS; ++k) {
    in->high[k] = high + (k - HIGH_REACH);
    in->sign[k] = 1;
  }
}

// Writes the mirrored samples beyond both ends of the two halves of a row
static void extend_row(int32_t *low, int32_t *high, int cols) {
  for (int i = 1; i <= REACH; ++i)
    for (int end = 0; end < 2; ++end) {
      const int to = end ? cols - 1 + i : -i;
      int sign;
      const int from = wv_mirror_signed(to, cols, &sign);
      low[to] = low[from];
      high[to] = sign < 0 ? wv_wrap_sub(0, high[from]) : high[from];
    }
}

// The smallest number of 32 bits has no opposite, so extend_row cannot turn it.
// Where it can be there, the samples whose inputs cross an end are done again
// with signs.
static void redo_ends(int32_t *dst, const int32_t *low, const int32_t *high,
                      int cols, const taps *t) {
  for (int x = 0; x < cols; ++x) {
    inputs in;
    if (x >= HIGH_REACH && x < cols - HIGH_REACH)
      continue;
    set_inputs(&in, low, high, x, cols, 1);
    join_plain(dst + 2 * x, dst + 2 * x + 1, &in, 0, t);
  }
}

// both passes

// Samples that half a row takes with those beyond its ends
static size_t count_row_room(int cols) {
  return WV_ROUND_UP(((size_t)cols + 2 * REACH) * sizeof(int32_t)) /
         sizeof(int32_t);
}

// Four halves of rows between the two passes, and the range of every low row
size_t wv_wave_work(int rows, int cols) {
  return 4 * count_row_room(cols) * sizeof(int32_t) +
         WV_ROUND_UP((size_t)rows * 2 * sizeof(int32_t));
}

void wv_wave_up(int32_t *dst, const int32_t *low, const int32_t *const high[3],
                const uint32_t *const peak[3], int sliceRows, int rows,
                int cols, int finest, void *work) {
  const kernels *best = pick(), *k = cols % best->lanes ? &plain : best;
  const size_t room = count_row_room(cols);
  int32_t(*range)[2] = (int32_t(*)[2])((int32_t *)work + 4 * room);
  int32_t *left[2], *right[2]; // of the even and the odd row
  inputs down[2], across[2];   // of the left and right half, of both rows
  int seen = 0;                // low rows that have their range
  taps t;
  set_taps(&t, finest);
  const tap_weights weights = weigh_taps(&t);
  for (int i = 0; i < 2; ++i) {
    left[i] = (int32_t *)work + (size_t)i * room + REACH;
    right[i] = left[i] + 2 * room;
    set_row_inputs(&across[i], left[i], right[i]);
  }
  for (int y = 0; y < rows; ++y, dst += 4 * (size_t)cols) {
    bounds first[2];
    for (; seen < rows && seen <= y + REACH; ++seen)
      k->range(range[seen], low + (size_t)seen * (size_t)cols, cols);
    bound_first_pass(first, (const int32_t(*)[2])range, peak, sliceRows, y,
                     rows);
    move_inputs(&down[0], low, high[1], y, rows, cols);
    move_inputs(&down[1], high[0], high[2], y, rows, cols);
    down[0].hasHigh = first[0].peak != 0;
    down[1].hasHigh = first[1].peak != 0;
    k->down(left[0], left[1], &down[0], cols, &t,
            choose_sums(&weights, &first[0]));
    k->down(right[0], right[1], &down[1], cols, &t,
            choose_sums(&weights, &first[1]));
    const bounds second = bound_second_pass(&weights, &first[0], &first[1]);
    const int sums = choose_sums(&weights, &second);
    for (int i = 0; i < 2; ++i) {
      int32_t *row = dst + 2 * (size_t)i * (size_t)cols;
      extend_row(left[i], right[i], cols);
      across[i].hasHigh = first[1].peak != 0 || first[1].top != 0;
      k->across(row, &across[i], cols, &t, sums);
      if (sums == ANY)
        redo_ends(row, left[i], right[i], cols, &t);
    }
  }
}
