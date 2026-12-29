// Reads the header of a tile into wv_tile and checks every field of it.
// wv_tile_header_read is at the end, and read_fields above it has the order of
// the fields. encode/tile_header.c writes them.
//
// The header is a single rANS stream. A state of 32 bits walks forward over
// words of 16 bits and ends at 2^16, where the writer began. The fields come in
// four forms, bits as they are, a choice between a few values with counts that
// say how likely each one is, a vector of numbers, and a grid of small values.

#include "tile_header.h"
#include "levels.h"

#include <string.h>

#define MAX_SCALE 63   // it has 6 bits
#define FIRST_SCALE 30 // guess for a subband with nothing before it
#define RAW_SCALE 15   // symbol of a scale that is far from its guess

typedef struct {
  const uint8_t *src;
  size_t words;
  size_t at; // goes past words in a damaged tile, which the end checks
  uint32_t state;
} reader;

static uint32_t read_word(reader *in) {
  uint32_t word = 0;
  if (in->at < in->words)
    word = in->src[2 * in->at] | (uint32_t)in->src[2 * in->at + 1] << 8;
  in->at++;
  return word;
}

// Takes a symbol out of the state. It has freq slots from low on.
static void advance(reader *in, uint32_t low, uint32_t freq) {
  const uint32_t state = freq * (in->state >> 16) + (in->state & 0xffffu) - low;
  in->state = state < WV_RANS_ONE ? state << 16 | read_word(in) : state;
}

// freq has at least two entries and adds up to 2^16
static int read_symbol(reader *in, const uint16_t *freq) {
  const uint32_t slot = in->state & 0xffffu;
  uint32_t low = 0;
  int i = 0;
  while (slot >= low + freq[i])
    low += freq[i++];
  advance(in, low, freq[i]);
  return i;
}

// n bits, up to 32, sixteen at a time and the low ones first
static uint32_t read_bits(reader *in, int n) {
  uint32_t v = 0;
  int at = 0;
  for (; n > 16; n -= 16, at += 16)
    v |= read_bits(in, 16) << at;
  if (n > 0) {
    const uint32_t part = (in->state & 0xffffu) >> (16 - n);
    advance(in, part << (16 - n), 1u << (16 - n));
    v |= part << at;
  }
  return v;
}

void wv_frequencies(uint16_t *freq, const uint32_t *count, int n) {
  uint64_t total = 0;
  uint32_t left = WV_RANS_ONE;
  int top = 0; // the largest count, which gets what the divisions drop
  for (int i = 0; i < n; ++i) {
    total += count[i];
    if (count[i] > count[top])
      top = i;
  }
  for (int i = 0; i < n; ++i) {
    freq[i] = (uint16_t)(1 + count[i] * (uint64_t)(WV_RANS_ONE - (uint32_t)n) /
                                 total);
    left -= freq[i];
  }
  freq[top] = (uint16_t)(freq[top] + left);
}

static int read_counted(reader *in, const uint32_t *count, int n) {
  uint16_t freq[WV_MAX_CHOICES];
  wv_frequencies(freq, count, n);
  return read_symbol(in, freq);
}

// One of n values that are as likely as each other. One value takes no bits.
static int read_uniform(reader *in, int n) {
  uint32_t count[WV_MAX_CHOICES];
  if (n < 2)
    return 0;
  for (int i = 0; i < n; ++i)
    count[i] = 1;
  return read_counted(in, count, n);
}

// vectors and grids

wv_vector_model wv_find_vector_model(int model) {
  const int half = WV_VECTOR_MODELS / 2;
  const int context = model < half ? 2 * model + 1 : 61 + 2 * (model & 1);
  const int more = model < half ? 0 : (model - half + 2) / 2;
  const wv_vector_model found = {wvt_freq[WVT_LOW + context],
                                 wv_low_band_raw_bits(context) + more};
  return found;
}

// A symbol of a table for levels, whose frequencies add up to 2^12
static int read_level_symbol(reader *in, const uint16_t *freq) {
  uint16_t wide[16];
  for (int i = 0; i < 16; ++i)
    wide[i] = (uint16_t)(freq[i] << 4);
  return read_symbol(in, wide);
}

// n numbers. The model comes first, and each number is a symbol, the
// Exp-Golomb code of the open one, its raw bits, and a sign when it is not 0.
static void read_vector(reader *in, int32_t *values, int n) {
  const wv_vector_model model = wv_find_vector_model((int)read_bits(in, 6));
  for (int i = 0; i < n; ++i) {
    uint32_t v = (uint32_t)read_level_symbol(in, model.freq);
    if (v == WV_OPEN_SYMBOL) {
      int zeros = 0;
      while (zeros < WV_MAX_ZEROS && !read_bits(in, 1))
        ++zeros;
      v += (1u << zeros | read_bits(in, zeros)) - 1;
    }
    v = v << model.rawBits | read_bits(in, model.rawBits);
    values[i] = v > 0 && read_bits(in, 1)
                    ? -(int32_t)wv_min_u32(v, WV_MAX_VALUE)
                    : (int32_t)wv_min_u32(v, WV_MAX_VALUE);
  }
}

int64_t wv_ref_weights_size(const wv_tile *tile, int band) {
  int64_t sum = 0;
  for (int i = 0; i < tile->refs * tile->window * tile->window; ++i) {
    const int64_t weight = tile->refWeights[band][i];
    sum += weight < 0 ? -weight : weight;
  }
  return sum;
}

int wv_any_outside(const int32_t *values, int n, int32_t limit) {
  for (int i = 0; i < n; ++i)
    if (values[i] < -limit || values[i] > limit)
      return 1;
  return 0;
}

// Values from 0 to values - 1 on a grid. The neighbours at the left and above
// choose which counts a value uses, and every value adds to them.
static void read_grid(reader *in, uint8_t *grid, int values, int rows,
                      int cols) {
  enum { OUTSIDE = WV_GRID_VALUES };
  uint32_t counts[OUTSIDE + 1][OUTSIDE + 1][WV_GRID_VALUES] = {{{0}}};
  uint8_t seen[OUTSIDE + 1][OUTSIDE + 1] = {{0}};
  for (int y = 0; y < rows; ++y)
    for (int x = 0; x < cols; ++x) {
      uint8_t *value = grid + (size_t)y * (size_t)cols + x;
      const int left = x > 0 ? value[-1] : OUTSIDE;
      const int above = y > 0 ? value[-cols] : OUTSIDE;
      uint32_t *count = counts[left][above];
      if (!seen[left][above]) {
        seen[left][above] = 1;
        wv_grid_count(count, values, left, above);
      }
      *value = (uint8_t)read_counted(in, count, values);
      count[*value] += WV_GRID_ADDS;
    }
}

// the fields

// Both sides are halved while they are even, and the low band keeps at least
// two rows and two columns.
int wv_max_depths(int paddedRows, int paddedCols) {
  int depths = 0;
  while (depths < WV_MAX_DEPTHS && !((paddedRows | paddedCols) >> depths & 1) &&
         wv_min(paddedRows, paddedCols) >> depths > 2)
    ++depths;
  return depths;
}

static void read_depths(reader *in, wv_tile *tile) {
  tile->depths = wv_max_depths(tile->paddedRows, tile->paddedCols) -
                 read_counted(in, WV_DEPTHS_COUNT, WV_MAX_DEPTHS);
}

// The size of the mask as the number of its highest bit and the bits under it
static void read_mask_size(reader *in, wv_tile *tile) {
  if (read_bits(in, 1)) {
    const int highest = (int)read_bits(in, 5);
    tile->maskBytes = (size_t)1 << highest | read_bits(in, highest);
  }
}

static int read_limits(reader *in, wv_tile *tile) {
  const int sent = (int)read_bits(in, 1);
  tile->minPixel = sent ? (int)read_bits(in, 16) : 1;
  tile->maxPixel = sent ? (int)read_bits(in, 16) : 65535;
  return tile->minPixel < 1 || tile->minPixel > tile->maxPixel ? WV_CORRUPT
                                                               : WV_OK;
}

// How far every band was shifted, and the height of the clouds
static int read_alignment(reader *in, wv_tile *tile) {
  const int rows = tile->paddedRows / 64, cols = tile->paddedCols / 64;
  int32_t shifts[2 * WV_MAX_BANDS];
  if (!tile->aligned)
    return WV_OK;
  read_vector(in, shifts, 2 * tile->bands);
  if (wv_any_outside(shifts, 2 * tile->bands, WV_MAX_SHIFT))
    return WV_CORRUPT;
  for (int i = 0; i < 2 * tile->bands; ++i)
    tile->shift[i / 2][i % 2] = shifts[i];
  if (read_bits(in, 1)) // the same height everywhere
    memset(tile->cloudHeight, 4, (size_t)(rows * cols));
  else
    read_grid(in, tile->cloudHeight, WV_MAX_CLOUD_HEIGHT + 1, rows, cols);
  return WV_OK;
}

// With a sum under 2^15 the sums of pixels stay in 32 bits
static int are_weights_small(const wv_tile *tile) {
  for (int b = 0; b < tile->bands; ++b)
    if (wv_ref_weights_size(tile, b) > WV_MAX_REF_WEIGHTS)
      return 0;
  return 1;
}

// The weights of the center of the window come first, for every reference and
// band. The others follow, band by band, and share a shift, because they do not
// have to be so fine.
static int read_prediction(reader *in, wv_tile *tile) {
  const int pixels = tile->window * tile->window, center = pixels / 2;
  int32_t values[WV_MAX_WINDOW_PIXELS];
  if (pixels == 0)
    return WV_OK;
  for (int r = 0; r < tile->refs; ++r) {
    read_vector(in, values, tile->bands);
    for (int b = 0; b < tile->bands; ++b)
      tile->refWeights[b][r * pixels + center] = values[b];
  }
  if (pixels > 1) {
    const int shift = (int)read_bits(in, 3);
    for (int b = 0; b < tile->bands; ++b)
      for (int r = 0; r < tile->refs; ++r) {
        read_vector(in, values, pixels - 1);
        if (wv_any_outside(values, pixels - 1, WV_MAX_REF_WEIGHTS >> shift))
          return WV_CORRUPT;
        for (int i = 0; i < pixels - 1; ++i)
          tile->refWeights[b][r * pixels + i + (i >= center)] =
              values[i] * (1 << shift);
      }
  }
  return are_weights_small(tile) ? WV_OK : WV_CORRUPT;
}

// The bits of the angles of every row, 0 or 2 to 11. The symbol 0 means that
// the row has no angles, and any other one is a bit less than the precision.
static void read_precisions(reader *in, int *bits, int rows) {
  int symbol = 0;
  for (int k = 0; k < rows; ++k) {
    uint32_t count[WV_ANGLE_BITS];
    wv_precision_count(count, symbol);
    symbol = k > 0 ? read_counted(in, count, WV_ANGLE_BITS)
                   : read_uniform(in, WV_ANGLE_BITS);
    bits[k] = symbol > 0 ? symbol + 1 : 0;
  }
}

static int read_rotations(reader *in, wv_rotations *rotations, int bands,
                          int components) {
  const int rows = wv_min(components, bands - 1); // the last one has no angles
  int32_t angles[WV_MAX_BANDS * WV_MAX_BANDS / 2];
  int n = 0;
  memset(rotations, 0, sizeof(*rotations));
  read_precisions(in, rotations->bits, rows);
  for (int k = 0; k < rows; ++k)
    n += rotations->bits[k] ? bands - 1 - k : 0;
  if (n > 0)
    read_vector(in, angles, n);
  n = 0;
  for (int k = 0; k < rows; ++k)
    for (int i = 0; i < bands - 1 - k && rotations->bits[k]; ++i) {
      if (wv_any_outside(&angles[n], 1, 1 << rotations->bits[k]))
        return WV_CORRUPT;
      rotations->angle[k][i] = angles[n++];
    }
  return WV_OK;
}

// The band matrix, the class matrices and the class of every cell
static int read_matrices(reader *in, wv_tile *tile) {
  const int rows = tile->paddedRows / 16, cols = tile->paddedCols / 16;
  wv_rotations rotations;
  tile->components = read_uniform(in, tile->bands) + 1;
  tile->classes = read_counted(in, WV_CLASSES_COUNT, WV_MAX_CLASSES) + 1;
  tile->hasClassMix = (int)read_bits(in, 1);
  if (tile->hasClassMix && tile->components != tile->bands)
    return WV_CORRUPT;
  if (read_rotations(in, &rotations, tile->bands, tile->components) != WV_OK)
    return WV_CORRUPT;
  wv_build_matrix(tile->mix, &rotations, tile->bands, tile->components);
  for (int i = 0; i < 2 * tile->classes && tile->hasClassMix; ++i) {
    if (read_rotations(in, &rotations, tile->bands, tile->bands) != WV_OK)
      return WV_CORRUPT;
    wv_build_matrix(tile->classMix[i / tile->classes][i % tile->classes],
                    &rotations, tile->bands, tile->bands);
  }
  if (tile->classes > 1)
    read_grid(in, tile->classMap, tile->classes, rows, cols);
  return WV_OK;
}

// The kind of every component at a depth
static void read_kinds(reader *in, wv_tile *tile, int depth) {
  uint32_t count[WV_FILTER_KINDS];
  const int kinds = wv_kind_count(count, depth);
  for (int c = 0; c < tile->components && wv_has_filter(tile, depth); ++c) {
    const int kind = read_counted(in, count, kinds);
    tile->filterKind[depth][c] = (uint8_t)kind;
    count[kind] += WV_KIND_ADDS;
  }
}

// The kinds from depth 2 to 0 and then the taps of depth 0, which are the only
// ones that a tile brings
static int read_filters(reader *in, wv_tile *tile) {
  int32_t values[WV_FILTER_TAPS];
  int some = 0, taps;
  for (int depth = 2; depth >= 0; --depth)
    read_kinds(in, tile, depth);
  for (int c = 0; c < tile->components; ++c)
    some |= tile->filterKind[0][c];
  if (!some)
    return WV_OK;
  tile->crossPlanes = (int)read_bits(in, 2);
  taps = 24 + 3 * tile->crossPlanes;
  for (int c = 0; c < tile->components; ++c)
    for (int a = 0; a < wv_filter_activities(tile->filterKind[0][c]); ++a) {
      if (!read_bits(in, 1))
        continue; // all of them are 0
      read_vector(in, values, taps);
      if (wv_any_outside(values, taps, 127))
        return WV_CORRUPT;
      for (int i = 0; i < taps; ++i)
        tile->filterTaps[c][a][i] = (int8_t)values[i];
    }
  return WV_OK;
}

// The guess is what the last component has there, plus three quarters of how
// much the subband before differs between the two.
int wv_guess_scale(const uint8_t *scale, const uint8_t *last, int s) {
  const int before = s > 0 ? scale[s - 1] : 0;
  const int same = last ? last[s] : 0;
  const int lastBefore = last && s > 0 ? last[s - 1] : 0;
  int guess = same;
  if (same == 0)
    return before ? before : FIRST_SCALE;
  if (before && lastBefore)
    guess += 3 * (before - lastBefore) / 4;
  return wv_clamp(guess, 1, MAX_SCALE);
}

int wv_scale_row(const uint8_t *last, int s, int depths) {
  const int depth = depths - (s + 2) / 3; // the low band is one more
  return !last ? 0 : !last[s] ? 1 : 2 + wv_min(depth, 4);
}

// Symbol 0 is a scale of 0. After it come the distances to the guess 0, 1, -1,
// 2, -2 and so on.
static uint8_t read_scale(reader *in, const uint8_t *scale, const uint8_t *last,
                          int s, int depths) {
  const int symbol = read_symbol(in, wvt_scale[wv_scale_row(last, s, depths)]);
  const int distance = symbol % 2 ? -(symbol / 2) : symbol / 2;
  if (symbol == 0)
    return 0;
  if (symbol == RAW_SCALE)
    return (uint8_t)read_bits(in, 6);
  return (uint8_t)wv_clamp(wv_guess_scale(scale, last, s) + distance, 1,
                           MAX_SCALE);
}

static void read_scales(reader *in, wv_tile *tile) {
  const uint8_t *last = NULL; // the closest component before with levels
  for (int c = 0; c < tile->components; ++c) {
    uint8_t *scale = tile->scale[c];
    if (!read_symbol(in, wvt_scale[WVT_SCALE_HAS_LEVELS]))
      continue;
    for (int s = 0; s < 1 + 3 * tile->depths; ++s)
      scale[s] = read_scale(in, scale, last, s, tile->depths);
    last = scale;
  }
}

int wv_has_levels(const wv_tile *tile, int component) {
  int some = 0;
  for (int s = 0; s < 1 + 3 * tile->depths; ++s)
    some |= tile->scale[component][s];
  return some != 0;
}

// The filters look at other components that have levels, so there have to be as
// many.
static int has_cross_planes(const wv_tile *tile) {
  int withLevels = 0;
  for (int c = 0; c < tile->components; ++c)
    withLevels += wv_has_levels(tile, c);
  return tile->crossPlanes == 0 || tile->crossPlanes < withLevels;
}

static int read_fields(reader *in, wv_tile *tile) {
  tile->aligned = (int)read_bits(in, 1);
  // 0 to 3 are no prediction and windows of 1, 3 and 5 pixels a side
  tile->window = tile->refs > 0 ? wv_max(2 * (int)read_bits(in, 2) - 1, 0) : 0;
  read_depths(in, tile);
  if (tile->depths < 1)
    return WV_CORRUPT;
  tile->stepIndex = (int)read_bits(in, 14);
  read_mask_size(in, tile);
  if (read_limits(in, tile) != WV_OK || read_alignment(in, tile) != WV_OK ||
      read_prediction(in, tile) != WV_OK)
    return WV_CORRUPT;
  read_vector(in, tile->mean, tile->bands);
  if (wv_any_outside(tile->mean, tile->bands, WV_MAX_MEAN) ||
      read_matrices(in, tile) != WV_OK || read_filters(in, tile) != WV_OK)
    return WV_CORRUPT;
  read_scales(in, tile);
  return has_cross_planes(tile) ? WV_OK : WV_CORRUPT;
}

int wv_tile_header_read(wv_tile *tile, int bands, int rows, int cols, int refs,
                        const uint8_t *src, size_t size, size_t *pos) {
  reader in = {src, size / 2, 0, 0};
  if (bands < 1 || bands > WV_MAX_BANDS || refs < 0 || refs > WV_MAX_REFS ||
      rows < 1 || rows > WV_MAX_TILE_SIDE || cols < 1 ||
      cols > WV_MAX_TILE_SIDE)
    return WV_ARGUMENT;
  memset(tile, 0, sizeof(*tile));
  tile->bands = bands;
  tile->rows = rows;
  tile->cols = cols;
  tile->refs = refs;
  tile->paddedRows = (rows + 63) / 64 * 64;
  tile->paddedCols = (cols + 63) / 64 * 64;
  in.state = read_word(&in);
  in.state |= read_word(&in) << 16;
  if (read_fields(&in, tile) != WV_OK || in.at > in.words ||
      in.state != WV_RANS_ONE || tile->maskBytes > size - 2 * in.at)
    return WV_CORRUPT;
  *pos = 2 * in.at;
  return WV_OK;
}
