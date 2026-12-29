// The cells where the search compares the bands. Part of align.c.
//
// A cell has 4 x 4 coefficients of one subband of depth 0 or 1 of the 9/7
// wavelet. LANES cells go together in a batch, which has a row of LANES floats
// for each of the 16 coefficients, so that the loops over cells become vectors.
// The cells of a band stand in this order, HL, LH and HH of depth 0 and then
// those of depth 1, row by row.

#include "wave_taps.h" // WVE_LIFT_97, WVE_GAIN_97

#define LANES 16
#define CELL_COEFS 16
#define BATCH (CELL_COEFS * LANES)

// the wavelet, one row after the other
//
// The planes come row by row from align_move.h, so the wavelet takes them in
// the same way and never needs a whole plane.

// Splits a row of 2 n samples in n low and n high ones. room has 2 n + 2.
static void split_row(float *restrict out, const float *restrict x, int n,
                      float *restrict room) {
  float *restrict even = room, *restrict odd = room + n + 2;
  for (int i = 0; i < n; ++i) {
    even[i] = x[2 * i];
    odd[i] = x[2 * i + 1];
  }
  even[n] = even[n - 1];
  for (int i = 0; i < n; ++i)
    odd[i] += WVE_LIFT_97[0] * (even[i] + even[i + 1]);
  odd[-1] = odd[0];
  for (int i = 0; i < n; ++i)
    even[i] += WVE_LIFT_97[1] * (odd[i - 1] + odd[i]);
  even[n] = even[n - 1];
  for (int i = 0; i < n; ++i)
    odd[i] += WVE_LIFT_97[2] * (even[i] + even[i + 1]);
  odd[-1] = odd[0];
  for (int i = 0; i < n; ++i)
    out[i] = WVE_GAIN_97 * (even[i] + WVE_LIFT_97[3] * (odd[i - 1] + odd[i]));
  for (int i = 0; i < n; ++i)
    out[n + i] = 1 / WVE_GAIN_97 * odd[i];
}

// How much the rows over and under count in the second and in the last step of
// the lifting. At the first row of a plane both are the same row.
typedef struct {
  float over1, under1, over3, under3;
} lift_weights;

// The four steps of the lifting down the columns, for a pair of rows. The odd
// row of pair i comes in with the even row of pair i + 1, and pair i - 1 comes
// out. In between, even0 is the even row of pair i, odd1 and even2 are pair i -
// 1 after its first steps and odd3 is the odd row of pair i - 2.
static void lift_rows(float *restrict low, float *restrict high,
                      float *restrict even0, float *restrict odd1,
                      float *restrict even2, float *restrict odd3,
                      const float *restrict odd, const float *restrict next,
                      lift_weights w, int n) {
  for (int x = 0; x < n; ++x) {
    const float o = odd[x] + WVE_LIFT_97[0] * (even0[x] + next[x]);
    const float e = even0[x] + w.over1 * odd1[x] + w.under1 * o;
    const float p = odd1[x] + WVE_LIFT_97[2] * (even2[x] + e);
    low[x] = WVE_GAIN_97 * (even2[x] + w.over3 * odd3[x] + w.under3 * p);
    high[x] = 1 / WVE_GAIN_97 * p;
    even0[x] = next[x];
    odd1[x] = o;
    even2[x] = e;
    odd3[x] = p;
  }
}

// One depth of the wavelet, which takes a row at a time and gives a pair of
// rows of the subbands for every two. low has LL and HL side by side, and high
// LH and HH.
typedef struct {
  int rows, cols; // of a subband
  int taken;      // rows that came in
  float *odd, *next, *even0, *odd1, *even2, *odd3;
  float *low, *high; // the pair that came out last
  float *room;
} halver;

#define HALVER_ROWS 9 // of cols + 2 samples, cols being that of the plane

// For a plane of rows x cols. Returns the room after its own.
static float *halver_init(halver *h, int rows, int cols, float *room) {
  float **row[HALVER_ROWS] = {&h->odd,  &h->next,  &h->even0,
                              &h->odd1, &h->even2, &h->odd3,
                              &h->low,  &h->high,  &h->room};
  h->rows = rows / 2;
  h->cols = cols / 2;
  for (int i = 0; i < HALVER_ROWS; ++i, room += cols + 2)
    *row[i] = room;
  return room;
}

static void halver_start(halver *h) {
  const size_t row = 2 * (size_t)h->cols * sizeof(float);
  h->taken = 0;
  memset(h->odd1, 0, row);
  memset(h->even2, 0, row);
  memset(h->odd3, 0, row);
}

static void halver_lift(halver *h, lift_weights w) {
  lift_rows(h->low, h->high, h->even0, h->odd1, h->even2, h->odd3, h->odd,
            h->next, w, 2 * h->cols);
}

// Takes a row of the plane. Returns the number of the pair that came out, or -1
// for none.
static int halver_take(halver *h, const float *x) {
  const float b = WVE_LIFT_97[1], d = WVE_LIFT_97[3];
  const int y = h->taken++, i = y / 2 - 1 + (y & 1);
  split_row(y & 1 ? h->odd : y == 0 ? h->even0 : h->next, x, h->cols, h->room);
  if (y == 0 || ((y & 1) && y < 2 * h->rows - 1))
    return -1;
  if (y & 1) // under the last row there is only its mirror
    memcpy(h->next, h->even0, 2 * (size_t)h->cols * sizeof(float));
  const lift_weights w = {i == 0 ? 0 : b, i == 0 ? 2 * b : b, i == 1 ? 0 : d,
                          i == 1 ? 2 * d : d};
  halver_lift(h, w);
  return i - 1;
}

// The pair after one that came out. The last row of the plane gives two of
// them, and otherwise this is -1.
static int halver_next(halver *h, int pair) {
  const lift_weights w = {0, 0, WVE_LIFT_97[3], WVE_LIFT_97[3]};
  if (h->taken < 2 * h->rows || pair != h->rows - 2)
    return -1;
  memcpy(h->even0, h->even2, 2 * (size_t)h->cols * sizeof(float));
  halver_lift(h, w);
  return h->rows - 1;
}

// cells

static int count_cells(int rows, int cols) {
  return 3 * (rows / 8) * (cols / 8) + 3 * (rows / 16) * (cols / 16);
}

// Puts row r of a subband of n columns in its cells, the first of which is
// number first. Batch i goes to slot[i], or nowhere when that is negative. The
// coefficients are divided by 4, the root of their count, and so a sum of 16
// products is a covariance.
static void put_cells(float *restrict cells, const int32_t *restrict slot,
                      int first, int r, const float *restrict x, int n) {
  int c = first + r / 4 * (n / 4);
  cells += 4 * (r % 4) * LANES;
  if (n % 64 == 0 && c % LANES == 0) { // whole batches
    for (; n > 0; n -= 64, x += 64, c += LANES)
      if (slot[c / LANES] >= 0) {
        float *restrict to = cells + (ptrdiff_t)slot[c / LANES] * BATCH;
        for (int k = 0; k < 4; ++k)
          for (int l = 0; l < LANES; ++l)
            to[k * LANES + l] = .25F * x[4 * l + k];
      }
    return;
  }
  for (; n > 0; n -= 8, x += 8, c += 2) // a row has an even count of cells
    if (slot[c / LANES] >= 0) {
      float *restrict to =
          cells + (ptrdiff_t)slot[c / LANES] * BATCH + c % LANES;
      for (int k = 0; k < 4; ++k)
        for (int l = 0; l < 2; ++l)
          to[k * LANES + l] = .25F * x[4 * l + k];
    }
}

// Takes the rows of a plane and leaves the cells of the two depths
typedef struct {
  halver depth[2];
  float *cells;
  const int32_t *slot;
} cell_writer;

static void put_pair(cell_writer *w, int depth, int r) {
  const halver *h = &w->depth[depth], *full = &w->depth[0];
  const int cells = h->rows / 4 * (h->cols / 4); // of a subband
  const int first = depth == 0 ? 0 : 3 * (full->rows / 4 * (full->cols / 4));
  put_cells(w->cells, w->slot, first, r, h->low + h->cols, h->cols);
  put_cells(w->cells, w->slot, first + cells, r, h->high, h->cols);
  put_cells(w->cells, w->slot, first + 2 * cells, r, h->high + h->cols,
            h->cols);
}

// The low rows of depth 0 are the plane of depth 1
static void put_row(cell_writer *w, int depth, const float *x) {
  halver *h = &w->depth[depth];
  for (int r = halver_take(h, x); r >= 0; r = halver_next(h, r)) {
    put_pair(w, depth, r);
    if (depth == 0)
      put_row(w, 1, h->low);
  }
}
