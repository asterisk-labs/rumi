// Moves a plane as the heights of the clouds say. Part of align.c.
//
// A plane moves by a fraction of a pixel that changes from place to place, and
// the decoder has to undo that exactly, or the error would grow. An
// interpolation cannot be undone, but this can,
//
//   x[p] += a[p] (x[p + 1] - x[p - 1])   from the first sample to the last,
//
// where x[p - 1] has moved already and x[p + 1] has not. While a does not
// change it is an all-pass filter, which moves the samples and keeps their
// energy. From the last sample to the first, with a minus, it goes back. The
// two samples at the ends stay as they are. One pass moves by 2 w samples when
// a is about -w / (1 + w), which is only good for a small part of a pixel, so a
// shift takes several passes. They run together, each one a sample behind the
// one before.

// The heights between every sample and the next one, down the rows and along
// them, with 4096 for a unit of height. The arrays are for the coefficients
// below, and nothing when the whole tile has one height.
typedef struct {
  wv_heights heights;
  int exact; // the coefficients have the roundings of the decoder
  int rows, cols;
  uint16_t *betweenRows;
  uint16_t *betweenCols; // of WV_SHIFT_LANES rows at a time, column by column
} height_field;

// The passes that move a band along one axis
typedef struct {
  wv_passes passes;
  float flat[WV_FADE + 1]; // the coefficient by the distance to the border,
                           // when the tile has one height
} axis_shift;

static size_t height_field_bytes(int blockRows, int rows, int cols) {
  return (2 * (size_t)rows + (size_t)blockRows) * (size_t)cols *
         sizeof(uint16_t);
}

// room has height_field_bytes, or nothing for a single height
static void set_height_field(height_field *f, wv_heights heights, int exact,
                             int rows, int cols, void *room) {
  const size_t area = (size_t)rows * (size_t)cols;
  f->heights = heights;
  f->exact = exact;
  f->rows = rows;
  f->cols = cols;
  f->betweenRows = room;
  if (heights.flat)
    return;
  f->betweenCols = f->betweenRows + area;
  uint16_t *pairs = f->betweenCols + area;
  for (int y = 0; y < rows; ++y)
    wv_row_heights(f->betweenRows + (size_t)y * (size_t)cols, &f->heights, y,
                   rows);
  wv_pair_heights(pairs, &f->heights);
  for (int y = 0; y < rows; y += WV_SHIFT_LANES)
    wv_column_heights(f->betweenCols + (size_t)y * (size_t)cols, pairs,
                      &f->heights, y);
}

// The coefficients of the decoder, to the last bit. shift is that of wv_passes.
static void find_exact_coefs(float *restrict a, const uint16_t *restrict height,
                             int shift, int n) {
  for (int i = 0; i < n; ++i) {
    const int32_t w = 2 * ((height[i] * shift + 16384) >> 15);
    const int32_t w2 = (w * w + 16384) >> 15;
    const int32_t w3 = (w2 * w + 16384) >> 15, w4 = (w2 * w2 + 16384) >> 15;
    a[i] = (float)(w2 - w - w3 + w4) * (1.F / 32768);
  }
}

// The same without the roundings, which is enough for the search
static void find_quick_coefs(float *restrict a, const uint16_t *restrict height,
                             int shift, int n) {
  const float unit = (float)shift * (1.F / (1 << 29));
  for (int i = 0; i < n; ++i) {
    const float w = (float)height[i] * unit;
    a[i] = w * (w - 1) * (1 + w * w);
  }
}

static void find_coefs(const height_field *f, float *a, const uint16_t *height,
                       int shift, int n) {
  if (f->exact)
    find_exact_coefs(a, height, shift, n);
  else
    find_quick_coefs(a, height, shift, n);
}

// shift is in 1/64 pixel for a cloud of height 4
static void set_axis_shift(axis_shift *s, int32_t shift,
                           const height_field *f) {
  uint16_t height[WV_FADE + 1];
  s->passes = wv_shift_passes(shift, f->heights.top);
  for (int p = 0; p <= WV_FADE; ++p) {
    height[p] = (uint16_t)(4096 * f->heights.top);
    wv_fade_heights(height + p, p, 2 * WV_FADE + 2, 1);
  }
  find_exact_coefs(s->flat, height, s->passes.shift, WV_FADE + 1);
}

// down the rows

static void move_row(float *restrict x, const float *restrict before,
                     const float *restrict after, const float *restrict a,
                     int n) {
  for (int i = 0; i < n; ++i)
    x[i] += a[i] * (after[i] - before[i]);
}

static void move_row_flat(float *restrict x, const float *restrict before,
                          const float *restrict after, float a, int n) {
  for (int i = 0; i < n; ++i)
    x[i] += a * (after[i] - before[i]);
}

// Rows that move while they come in. Row p stands at x + (p & mask) * stride,
// so x may be a whole plane or a ring of RING rows. The coefficients of a row
// wait in a ring too, until the last pass has gone over it.
#define RING 128 // more than the rows that come at once and the passes

typedef struct {
  const height_field *field;
  const axis_shift *shift;
  float *x;
  int mask;
  ptrdiff_t stride;
  float *coefs;
} row_mover;

// Moves all that can move now that the rows up to last are there. Returns how
// many rows are done. After the last row of the plane, last goes on until the
// last pass is over.
static int move_rows(const row_mover *m, int last) {
  const height_field *f = m->field;
  const int rows = f->rows, cols = f->cols, count = m->shift->passes.count;
  for (int j = wv_max(0, last - rows + 1); j < count && last - 1 - j >= 1;
       ++j) {
    const int p = last - 1 - j;
    float *x = m->x + (p & m->mask) * m->stride;
    const float *before = m->x + ((p - 1) & m->mask) * m->stride;
    const float *after = m->x + ((p + 1) & m->mask) * m->stride;
    float *a = m->coefs + (ptrdiff_t)(p & (RING - 1)) * cols;
    if (f->heights.flat) {
      move_row_flat(x, before, after,
                    m->shift->flat[wv_border_distance(p, rows)], cols);
      continue;
    }
    if (j == 0)
      find_coefs(f, a, f->betweenRows + (ptrdiff_t)p * cols,
                 m->shift->passes.shift, cols);
    move_row(x, before, after, a, cols);
  }
  return last >= rows - 1 + wv_max(count - 1, 0) ? rows
                                                 : wv_max(last - count + 1, 0);
}

// along the rows, WV_SHIFT_LANES of them at a time and turned into columns

// a has a coefficient for every sample. Without it flat has one by the distance
// to the border.
WV_INLINE void run_passes(float *x, const float *a, const float *flat, int cols,
                          int count) {
  for (int last = 2; last <= cols + count - 2; ++last)
    for (int j = wv_max(0, last - cols + 1); j < count && last - 1 - j >= 1;
         ++j) {
      const int p = last - 1 - j;
      float *here = x + (ptrdiff_t)p * WV_SHIFT_LANES;
      const float *own =
          flat == NULL ? a + (ptrdiff_t)p * WV_SHIFT_LANES : NULL;
      const float same = flat != NULL ? flat[wv_border_distance(p, cols)] : 0;
      for (int l = 0; l < WV_SHIFT_LANES; ++l)
        here[l] += (own != NULL ? own[l] : same) *
                   (here[l + WV_SHIFT_LANES] - here[l - WV_SHIFT_LANES]);
    }
}

static void move_turned(float *restrict x, const float *restrict a, int cols,
                        int count) {
  run_passes(x, a, NULL, cols, count);
}

static void move_turned_flat(float *restrict x, const float *restrict flat,
                             int cols, int count) {
  run_passes(x, NULL, flat, cols, count);
}

static void transpose(float *out, ptrdiff_t outStride, const float *in,
                      ptrdiff_t inStride, int rows, int cols) {
  for (int y = 0; y < rows; ++y)
    for (int x = 0; x < cols; ++x)
      out[x * outStride + y] = in[y * inStride + x];
}

// Moves WV_SHIFT_LANES rows, the ones of the plane from y on. room has 2
// WV_SHIFT_LANES cols samples.
static void move_along(float *out, ptrdiff_t outStride, const float *in,
                       ptrdiff_t inStride, const height_field *f,
                       const axis_shift *shift, int y, float *room) {
  const int cols = f->cols, count = shift->passes.count;
  float *a = room + (ptrdiff_t)WV_SHIFT_LANES * cols;
  transpose(room, WV_SHIFT_LANES, in, inStride, WV_SHIFT_LANES, cols);
  if (f->heights.flat) {
    move_turned_flat(room, shift->flat, cols, count);
  } else {
    find_coefs(f, a, f->betweenCols + (ptrdiff_t)y * cols, shift->passes.shift,
               WV_SHIFT_LANES * cols);
    move_turned(room, a, cols, count);
  }
  transpose(out, outStride, room, WV_SHIFT_LANES, cols, WV_SHIFT_LANES);
}
