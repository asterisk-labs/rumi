// Where the bands of a tile stand with respect to each other, at one size of
// the tile. Part of align.c.
//
// refine_shifts moves all the bands at the same time. The derivatives of the
// cost say where its lowest point should be, and then a look at the cost there
// says if that is true. When it is not, a shorter step is next.

#define FLAT 4 // the height of a cloud that moves by the shift of its band

typedef int32_t band_shift[2]; // down the rows and along them, 1/64 pixel

// The planes of all the bands, or of a part of the tile
typedef struct {
  int count, rows, cols;
  ptrdiff_t stride; // from a row to the next one
  const float *plane[MOST_BANDS];
} plane_set;

typedef struct {
  const plane_set *planes;
  height_field field;
  float noise;
  int first;          // the bands before this one stay where they are
  int32_t limit;      // of a shift
  int batches;        // of cells
  int sloped;         // how many of them have slopes
  int32_t *list;      // which ones
  int32_t *slopeSlot; // where the slopes of a batch are, or -1
  int32_t *cellSlot;  // where its cells are, which is 0, 1, 2 and so on
  float *cells[MOST_BANDS], *slope[2 * MOST_BANDS];
  // The shifts that the cells and the slopes of a band were made for
  band_shift cellsAt[MOST_BANDS], slopeAt[MOST_BANDS];
  uint8_t hasCells[MOST_BANDS], hasSlope[MOST_BANDS];
  float *height; // of every cell, over FLAT
  // Room for make_cells
  float *ring, *coefs, *turned, *fades, *down, *along;
  float *halverRoom[6];
  cell_writer writer[3]; // of the cells and of the two slopes
  float *derivativesRoom;
  double *gradient, *second, *system;
  void *memory, *fieldRoom;
} search;

#define NEAR 8           // the slopes hold for bands that move less than this
#define LONGEST_STEP 16  // of a band at a time
#define SLOPE_BATCHES 60 // that have slopes, or up to twice as many
#define ENOUGH 3e-5      // the part of the bits that is worth another look

// cells

// The slopes of a row, for a shift of 1/64 pixel. A pass with a small
// coefficient a adds a (x[p + 1] - x[p - 1]) to a sample, so a slope is that
// difference with the weight of slope_weight.
static void find_slopes(float *restrict down, float *restrict along,
                        const float *restrict before,
                        const float *restrict here, const float *restrict after,
                        float weight, const float *restrict fades, int n) {
  for (int i = 0; i < n; ++i)
    down[i] = weight * (after[i] - before[i]);
  along[0] = along[n - 1] = 0;
  for (int i = 1; i < n - 1; ++i)
    along[i] = fades[i] * (here[i + 1] - here[i - 1]);
}

// The weight for sample p of an axis. The difference spans two pixels, so it is
// half of 1/64, and less near the border, where the shift fades in.
static float slope_weight(int p, int len) {
  const float t = (float)wv_border_distance(p, len) / WV_FADE;
  return -1.F / 128 * t * t * (3 - 2 * t);
}

// Moves WV_SHIFT_LANES rows of a plane along them, into the ring
static void fill_ring(search *s, const float *plane, const axis_shift *along,
                      int y) {
  const int cols = s->planes->cols;
  const ptrdiff_t stride = s->planes->stride;
  float *to = s->ring + (ptrdiff_t)(y & (RING - 1)) * cols;
  if (along->passes.count > 0)
    move_along(to, cols, plane + y * stride, stride, &s->field, along, y,
               s->turned);
  for (int i = 0; i < WV_SHIFT_LANES && along->passes.count == 0; ++i)
    memcpy(to + (ptrdiff_t)i * cols, plane + (y + i) * stride,
           (size_t)cols * sizeof(*to));
}

// Makes the cells of band b for a shift, and its slopes there when they are
// asked for. The rows go one by one through the ring, where they move, and from
// there to the wavelet.
static void make_cells(search *s, int b, band_shift shift, int withSlopes) {
  const int rows = s->planes->rows, cols = s->planes->cols;
  const float *plane = s->planes->plane[b];
  axis_shift down, along;
  set_axis_shift(&down, shift[0], &s->field);
  set_axis_shift(&along, shift[1], &s->field);
  const int moves = down.passes.count > 0 || along.passes.count > 0;
  const row_mover mover = {&s->field, &down, s->ring, RING - 1, cols, s->coefs};
  // a band that does not move needs no ring
  const float *from = moves ? s->ring : plane;
  const ptrdiff_t stride = moves ? cols : s->planes->stride;
  const int mask = moves ? RING - 1 : -1;
  s->writer[0].cells = s->cells[b];
  for (int k = 0; k < (withSlopes ? 3 : 1); ++k) {
    halver_start(&s->writer[k].depth[0]);
    halver_start(&s->writer[k].depth[1]);
    if (k > 0)
      s->writer[k].cells = s->slope[2 * b + k - 1];
  }
  // Row y goes in and row out comes out, some rows later, when the row after it
  // is done too, because the slopes need it. After the last one has gone in y
  // keeps growing until all of them are out.
  for (int y = 0, done = moves ? 0 : rows, out = 0; out < rows; ++y) {
    if (moves && y < rows && y % WV_SHIFT_LANES == 0)
      fill_ring(s, plane, &along, y);
    if (moves)
      done = move_rows(&mover, y);
    for (; out < (done == rows ? rows : done - 1); ++out) {
      const float *here = from + (out & mask) * stride;
      put_row(&s->writer[0], 0, here);
      if (!withSlopes)
        continue;
      find_slopes(s->down, s->along,
                  from + (wv_max(out - 1, 0) & mask) * stride, here,
                  from + (wv_min(out + 1, rows - 1) & mask) * stride,
                  slope_weight(out, rows), s->fades, cols);
      put_row(&s->writer[1], 0, s->down);
      put_row(&s->writer[2], 0, s->along);
    }
  }
}

// heights

// The four blocks whose centers are around a pixel and how much each one counts
// for its height
typedef struct {
  int block[4];
  float weight[4];
} corners;

static corners corners_of(const wv_heights *h, int y, int x) {
  const float t = (float)y / (float)h->blockSide - .5F;
  const float u = (float)x / (float)h->blockSide - .5F;
  const float r = fminf(fmaxf(t, 0), (float)(h->rows - 1));
  const float s = fminf(fmaxf(u, 0), (float)(h->cols - 1));
  const int i = wv_min((int)r, wv_max(h->rows - 2, 0));
  const int j = wv_min((int)s, wv_max(h->cols - 2, 0));
  const int at = i * h->cols + j, down = h->rows > 1 ? h->cols : 0;
  const int along = h->cols > 1;
  const float p = r - (float)i, q = s - (float)j;
  const corners c = {{at, at + along, at + down, at + down + along},
                     {(1 - p) * (1 - q), (1 - p) * q, p * (1 - q), p * q}};
  return c;
}

// The height at the center of every cell, over FLAT, in the order of the cells
static void find_cell_heights(float *out, const wv_heights *h, int rows,
                              int cols) {
  for (int depth = 0; depth < 2; ++depth) {
    const int side = 8 << depth; // pixels of a cell
    const int down = rows / side, across = cols / side;
    for (int i = 0; i < 3 * down; ++i) // the three subbands
      for (int j = 0; j < across; ++j, ++out) {
        *out = (float)h->height[0] / FLAT;
        if (h->flat)
          continue;
        const corners c =
            corners_of(h, i % down * side + side / 2, j * side + side / 2);
        *out = 0;
        for (int k = 0; k < 4; ++k)
          *out += c.weight[k] * (float)h->height[c.block[k]] / FLAT;
      }
  }
}

// The search takes other heights. Only the cells of bands that do not move are
// still good.
static void set_heights(search *s, wv_heights h) {
  const plane_set *planes = s->planes;
  set_height_field(&s->field, h, 0, planes->rows, planes->cols, s->fieldRoom);
  find_cell_heights(s->height, &h, planes->rows, planes->cols);
  for (int b = 0; b < planes->count; ++b) {
    s->hasCells[b] &= s->cellsAt[b][0] == 0 && s->cellsAt[b][1] == 0;
    s->hasSlope[b] = 0;
  }
}

static wv_heights heights_of(const uint8_t *height, int rows, int cols,
                             int blockSide) {
  wv_heights h = {height, rows, cols, blockSide, 0, 1};
  for (int i = 0; i < rows * cols; ++i) {
    h.top = wv_max(h.top, height[i]);
    h.flat &= height[i] == height[0];
  }
  return h;
}

// The search takes other planes of the same shape
static void set_planes(search *s, const plane_set *planes) {
  s->planes = planes;
  memset(s->hasCells, 0, sizeof(s->hasCells));
  memset(s->hasSlope, 0, sizeof(s->hasSlope));
}

// steps

// The bits with some shifts. Those of every cell go to cellBits if that is not
// NULL. A band keeps its slopes while it stays near where they were taken.
static double price_shifts(search *s, band_shift *shift, int withSlopes,
                           float *cellBits) {
  for (int b = 0; b < s->planes->count; ++b) {
    const int far = abs(shift[b][0] - s->slopeAt[b][0]) >= NEAR ||
                    abs(shift[b][1] - s->slopeAt[b][1]) >= NEAR;
    const int newSlopes =
        withSlopes && b >= s->first && (!s->hasSlope[b] || far);
    if (s->hasCells[b] && !newSlopes && s->cellsAt[b][0] == shift[b][0] &&
        s->cellsAt[b][1] == shift[b][1])
      continue;
    make_cells(s, b, shift[b], newSlopes);
    s->hasCells[b] = 1;
    memcpy(s->cellsAt[b], shift[b], sizeof(band_shift));
    if (newSlopes) {
      s->hasSlope[b] = 1;
      memcpy(s->slopeAt[b], shift[b], sizeof(band_shift));
    }
  }
  return price_cells(cellBits, s->cells, s->planes->count, s->batches,
                     s->noise);
}

// The derivatives of the bits where the bands are now. Some batches stand for
// all of them. The rest of the factor is 8 log2 of the determinant, and the 2
// of align_slope.h.
static void differentiate(search *s) {
  const int moves = 2 * (s->planes->count - s->first);
  const double factor = CELL_COEFS / log(2) * s->batches / s->sloped;
  sum_derivatives(s->gradient, s->second, s->cells, s->slope + 2 * s->first,
                  s->height, s->list, s->sloped, s->planes->count, s->first,
                  s->noise, s->derivativesRoom);
  for (int t = 0; t < moves; ++t)
    s->gradient[t] *= factor;
  for (int t = 0; t < moves * moves; ++t)
    s->second[t] *= factor;
}

// Solves for the step to the lowest point. The ridge goes to the diagonal and
// makes the step shorter, and it grows until no band goes further than
// LONGEST_STEP. Moving all the bands together changes nothing, so when all of
// them can move something else has to hold their mean. Returns NULL when there
// is no such step.
static double *solve_step(search *s, double ridge) {
  const int free = s->planes->count - s->first, moves = 2 * free;
  const double *second = s->second;
  double *a = s->system, *step = a + moves * moves, mean = 0;
  for (int t = 0; t < moves; ++t)
    mean += fabs(second[t * moves + t]) / moves;
  for (int tries = 0; tries < 16; ++tries, ridge = 4 * ridge + 1e-4) {
    int fits;
    for (int t = 0; t < moves; ++t) {
      for (int w = 0; w < moves; ++w)
        a[t * moves + w] = second[t * moves + w] +
                           (s->first == 0 && t % 2 == w % 2 ? mean / free : 0);
      a[t * moves + t] +=
          ridge * (fabs(second[t * moves + t]) + mean / 8) + 1e-9;
      step[t] = -s->gradient[t];
    }
    fits = wve_solve(a, step, moves, 1);
    for (int t = 0; t < moves; ++t)
      fits &= fabs(step[t]) <= LONGEST_STEP;
    if (fits)
      return step;
  }
  return NULL;
}

// Sets to, the shifts after the next step. Returns the bits that it should save
// if the cost were a parabola.
static double propose_step(search *s, band_shift *to, band_shift *shift,
                           double ridge) {
  const int moves = 2 * (s->planes->count - s->first);
  double *step = solve_step(s, ridge), saves = 0;
  memcpy(to, shift, (size_t)s->planes->count * sizeof(*to));
  if (step == NULL)
    return 0;
  for (int t = 0; t < moves; ++t) {
    const int b = s->first + t / 2, axis = t % 2;
    const int32_t from = shift[b][axis];
    const int32_t there = from + (int32_t)rint(step[t]);
    to[b][axis] = wv_max(wv_min(there, s->limit), -s->limit);
    step[t] = to[b][axis] - from;
  }
  for (int t = 0; t < moves; ++t) {
    double sum = s->gradient[t];
    for (int w = 0; w < moves; ++w)
      sum += s->second[t * moves + w] * step[w] / 2;
    saves -= sum * step[t];
  }
  return saves;
}

// Moves the bands to where the bits are fewest near some shifts, and looks at
// the cost so many times at most. Returns the bits.
static double refine_shifts(search *s, band_shift *shift, int looks) {
  double ridge = 1e-3, bits = price_shifts(s, shift, 1, NULL);
  differentiate(s);
  for (int i = 1; i < looks; ++i) {
    band_shift to[MOST_BANDS];
    if (!(propose_step(s, to, shift, ridge) > ENOUGH * bits))
      break;
    const double there = price_shifts(s, to, 1, NULL), saved = bits - there;
    ridge = saved > 0 ? ridge / 8 : 64 * ridge + 1e-2;
    if (saved > 0) {
      bits = there;
      memcpy(shift, to, (size_t)s->planes->count * sizeof(*shift));
      if (saved < ENOUGH * bits)
        break;
      differentiate(s);
    }
  }
  return bits;
}

// memory

// A thousand cells say how the bits change as well as all of them do. The
// batches with slopes are spread as if at random.
static int takes_slopes(int batch, int batches) {
  const int part = wv_min(wv_max(batches / SLOPE_BATCHES, 1), 16);
  return ((uint32_t)batch * 2654435761U >> 16) % (uint32_t)part == 0;
}

// Takes all the arrays of a search from an arena. The first time the arena has
// no memory and only counts it.
static void take_arrays(search *s, wv_arena *a, int blockRows) {
  const size_t bands = (size_t)s->planes->count, cols = (size_t)s->planes->cols;
  const size_t batches = (size_t)s->batches, F = sizeof(float);
  const size_t moves = 2 * (bands - (size_t)s->first);
  s->list = wv_arena_take(a, batches * sizeof(*s->list));
  s->slopeSlot = wv_arena_take(a, batches * sizeof(*s->slopeSlot));
  s->cellSlot = wv_arena_take(a, batches * sizeof(*s->cellSlot));
  for (size_t b = 0; b < bands; ++b)
    s->cells[b] = wv_arena_take(a, batches * BATCH * F);
  for (size_t t = 2 * (size_t)s->first; t < 2 * bands; ++t)
    s->slope[t] = wv_arena_take(a, (size_t)s->sloped * BATCH * F);
  s->height = wv_arena_take(a, batches * LANES * F);
  s->ring = wv_arena_take(a, RING * cols * F);
  s->coefs = wv_arena_take(a, RING * cols * F);
  s->turned = wv_arena_take(a, 2 * WV_SHIFT_LANES * cols * F);
  s->fades = wv_arena_take(a, cols * F);
  s->down = wv_arena_take(a, cols * F);
  s->along = wv_arena_take(a, cols * F);
  s->derivativesRoom =
      wv_arena_take(a, derivatives_room((int)bands, (int)moves) * F);
  for (int k = 0; k < 6; ++k)
    s->halverRoom[k] = wv_arena_take(a, (cols + 2) * HALVER_ROWS * F);
  s->gradient = wv_arena_take(a, moves * sizeof(double));
  s->second = wv_arena_take(a, moves * moves * sizeof(double));
  s->system = wv_arena_take(a, (moves + 1) * moves * sizeof(double));
  s->fieldRoom = wv_arena_take(
      a, height_field_bytes(blockRows, s->planes->rows, s->planes->cols));
}

// A search over planes of one shape, whose first bands stay where they are. The
// heights may have up to blockRows rows of blocks. Free memory after it.
static int search_make(search *s, const plane_set *planes, float noise,
                       int first, int32_t limit, int blockRows) {
  const int cells = count_cells(planes->rows, planes->cols);
  const int batches = (cells + LANES - 1) / LANES;
  wv_arena arena = {0};
  s->noise = noise;
  s->first = first;
  s->limit = limit;
  s->batches = batches;
  s->sloped = 0;
  for (int i = 0; i < batches; ++i)
    s->sloped += takes_slopes(i, batches);
  set_planes(s, planes);
  take_arrays(s, &arena, blockRows);
  s->memory = malloc(arena.used + WV_ALIGN);
  if (s->memory == NULL)
    return WV_MEMORY;
  arena = (wv_arena){.base = wv_aligned(s->memory)};
  take_arrays(s, &arena, blockRows);
  for (int k = 0; k < 6; ++k)
    halver_init(&s->writer[k / 2].depth[k % 2], planes->rows >> k % 2,
                planes->cols >> k % 2, s->halverRoom[k]);
  for (int i = 0, n = 0; i < batches; ++i) {
    s->cellSlot[i] = i;
    s->slopeSlot[i] = takes_slopes(i, batches) ? n : -1;
    if (s->slopeSlot[i] >= 0)
      s->list[n++] = i;
  }
  for (int k = 0; k < 3; ++k)
    s->writer[k].slot = k == 0 ? s->cellSlot : s->slopeSlot;
  for (int x = 0; x < planes->cols; ++x)
    s->fades[x] = slope_weight(x, planes->cols);
  // the last batch may have fewer cells, and the others count as 0
  for (int b = 0; b < planes->count; ++b)
    memset(s->cells[b] + (ptrdiff_t)(batches - 1) * BATCH, 0,
           BATCH * sizeof(float));
  for (int t = 2 * first; t < 2 * planes->count; ++t)
    memset(s->slope[t] + (ptrdiff_t)(s->sloped - 1) * BATCH, 0,
           BATCH * sizeof(float));
  memset(s->height, 0, (size_t)batches * LANES * sizeof(float));
  memset(s->cellsAt, 0, sizeof(s->cellsAt));
  memset(s->slopeAt, 0, sizeof(s->slopeAt));
  return WV_OK;
}
