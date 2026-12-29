// Writes the header of a tile, which has all that the reader needs before the
// levels. trial.c calls wve_tile_header, and the files that choose the
// prediction and the filters ask here what their numbers would cost.
//
// It is the other side of decode/tile_header.c and has its order. The fields go
// through rANS, as levels.c explains, but with one state and with frequencies
// that add up to 2^16. That coder too has to begin with the last field. So
// write_fields leaves the interval of every field in a list, and code_list goes
// back over it.
//
// A field goes in one of four ways.
//
//   put_bits      when all its values are as likely
//   put_symbol    with the frequencies of a table
//   put_counted   with counts, which may grow with the values already sent
//   put_vector    for integers near 0 of any size, with a model for the size
//
// A value that the reader would refuse makes the header fail.

#include "codecs/wavelet/decode/tile_header.h"
#include "encoder.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MODELS_AROUND 4 // the models that are tried on each side of a guess

typedef struct {
  uint16_t start, freq; // of 2^16
} interval;

typedef struct {
  interval *list; // in the order of the reader
  size_t count, room;
  int status; // WV_NO_FIT for a value that the reader would refuse
} header_writer;

// What went wrong first stays
static void fail(header_writer *w, int status) {
  if (w->status == WV_OK)
    w->status = status;
}

// fields to intervals

static void put_interval(header_writer *w, uint32_t start, uint32_t freq) {
  if (w->count == w->room) {
    const size_t room = 2 * w->room + 1024;
    interval *list = realloc(w->list, room * sizeof(*list));
    if (list == NULL) {
      fail(w, WV_MEMORY);
      return;
    }
    w->list = list;
    w->room = room;
  }
  w->list[w->count].start = (uint16_t)start;
  w->list[w->count++].freq = (uint16_t)freq;
}

static void put_symbol(header_writer *w, const uint16_t *freq, int n, int v) {
  uint32_t start = 0;
  if (v < 0 || v >= n) {
    fail(w, WV_NO_FIT);
    return;
  }
  for (int i = 0; i < v; ++i)
    start += freq[i];
  put_interval(w, start, freq[v]);
}

// The low bits first, 16 at a time
static void put_bits(header_writer *w, uint32_t v, int bits) {
  if (bits < 32 && v >> bits)
    fail(w, WV_NO_FIT);
  for (; bits > 16; bits -= 16, v >>= 16)
    put_interval(w, v & 0xffffu, 1);
  if (bits > 0)
    put_interval(w, v << (16 - bits), 1u << (16 - bits));
}

static void put_counted(header_writer *w, const uint32_t *count, int n, int v) {
  uint16_t freq[WV_MAX_CHOICES];
  wv_frequencies(freq, count, n);
  put_symbol(w, freq, n, v);
}

// One of n values that are as likely, n may not be a power of two
static void put_uniform(header_writer *w, int n, int v) {
  uint32_t count[WV_MAX_CHOICES];
  for (int i = 0; i < n; ++i)
    count[i] = 1;
  if (n > 1)
    put_counted(w, count, n, v);
  else if (v != 0)
    fail(w, WV_NO_FIT);
}

// vectors

// A magnitude without its raw bits. Symbol WV_OPEN_SYMBOL stands for itself and
// all the larger ones, and then restBits zeros, a one and rest follow.
typedef struct {
  int symbol, restBits;
  uint32_t rest;
} value_parts;

static value_parts split_value(uint32_t magnitude, int rawBits) {
  const uint32_t v = magnitude >> rawBits;
  value_parts parts = {(int)wv_min_u32(v, WV_OPEN_SYMBOL), 0, 0};
  if (v >= WV_OPEN_SYMBOL) {
    parts.restBits = wv_high_bit(v - WV_OPEN_SYMBOL + 1);
    parts.rest = v - WV_OPEN_SYMBOL + 1 - (1u << parts.restBits);
  }
  return parts;
}

// Bits of a vector with a model, about what put_vector takes
static double bits_of_vector(const int32_t *v, int n, int modelIndex) {
  const wv_vector_model model = wv_find_vector_model(modelIndex);
  double bits = 6;
  for (int i = 0; i < n; ++i) {
    const value_parts parts = split_value(wv_abs(v[i]), model.rawBits);
    bits += 12 - log2(model.freq[parts.symbol]) + model.rawBits + (v[i] != 0);
    bits += parts.symbol == WV_OPEN_SYMBOL ? 2 * parts.restBits + 1 : 0;
  }
  return bits;
}

// Model t is for values around 2^(t / 2 - 8.6). Returns the one with the least
// bits near the mean size. Another one may take less, for example when a few
// values are much larger than the rest. The reader takes any.
static int choose_nearby_model(const int32_t *v, int n, double *bits) {
  double sum = 1e-3;
  int near, best = 0;
  for (int i = 0; i < n; ++i)
    sum += wv_abs(v[i]);
  near = wv_clamp((int)(2 * (log2(sum / n) + 8.6)), 0, WV_VECTOR_MODELS - 1);
  *bits = 1e300;
  for (int t = wv_max(near - MODELS_AROUND, 0);
       t <= wv_min(near + MODELS_AROUND, WV_VECTOR_MODELS - 1); ++t) {
    const double now = bits_of_vector(v, n, t);
    if (now < *bits) {
      *bits = now;
      best = t;
    }
  }
  return best;
}

double wve_vector_cost(const int32_t *v, int n) {
  double bits;
  choose_nearby_model(v, n, &bits);
  return bits;
}

static void put_vector(header_writer *w, const int32_t *v, int n) {
  double bits;
  const int modelIndex = choose_nearby_model(v, n, &bits);
  const wv_vector_model model = wv_find_vector_model(modelIndex);
  uint16_t freq[16];
  for (int i = 0; i < 16; ++i) // the ones of the levels are of 2^12
    freq[i] = (uint16_t)(model.freq[i] << 4);
  put_bits(w, (uint32_t)modelIndex, 6);
  for (int i = 0; i < n; ++i) {
    const uint32_t magnitude = wv_abs(v[i]);
    const value_parts parts = split_value(magnitude, model.rawBits);
    if (magnitude > WV_MAX_VALUE || parts.restBits >= WV_MAX_ZEROS)
      fail(w, WV_NO_FIT);
    put_symbol(w, freq, 16, parts.symbol);
    for (int j = 0; j < parts.restBits; ++j)
      put_bits(w, 0, 1);
    if (parts.symbol == WV_OPEN_SYMBOL)
      put_bits(w, 1, 1);
    put_bits(w, parts.rest, parts.restBits);
    put_bits(w, magnitude & ((1u << model.rawBits) - 1), model.rawBits);
    if (magnitude > 0)
      put_bits(w, v[i] < 0, 1);
  }
}

// The reader refuses values over most
static void put_checked_vector(header_writer *w, const int32_t *v, int n,
                               int32_t most) {
  if (wv_any_outside(v, n, most))
    fail(w, WV_NO_FIT);
  put_vector(w, v, n);
}

// A bit says whether there is something but zeros
static void put_sparse_vector(header_writer *w, const int32_t *v, int n) {
  const int some = wv_any_outside(v, n, 0);
  put_bits(w, (uint32_t)some, 1);
  if (some)
    put_vector(w, v, n);
}

// Values from 0 to values - 1 on a grid. The ones at the left and above choose
// the counts.
static void put_grid(header_writer *w, const uint8_t *grid, int values,
                     int rows, int cols) {
  enum { OUTSIDE = WV_GRID_VALUES };
  uint32_t counts[OUTSIDE + 1][OUTSIDE + 1][WV_GRID_VALUES] = {{{0}}};
  uint8_t seen[OUTSIDE + 1][OUTSIDE + 1] = {{0}};
  for (int y = 0; y < rows; ++y)
    for (int x = 0; x < cols; ++x) {
      const uint8_t *value = grid + (size_t)y * (size_t)cols + x;
      const int left = x > 0 ? value[-1] : OUTSIDE;
      const int above = y > 0 ? value[-cols] : OUTSIDE;
      uint32_t *count = counts[left][above];
      if (*value >= values) {
        fail(w, WV_NO_FIT);
        return;
      }
      if (!seen[left][above]) {
        seen[left][above] = 1;
        wv_grid_count(count, values, left, above);
      }
      put_counted(w, count, values, *value);
      count[*value] += WV_GRID_ADDS;
    }
}

// the parts of the header

static void write_depths(header_writer *w, const wv_tile *tile) {
  put_counted(w, WV_DEPTHS_COUNT, WV_MAX_DEPTHS,
              wv_max_depths(tile->paddedRows, tile->paddedCols) - tile->depths);
}

// The number of bits under the highest one of the size, and then these
static void write_mask_size(header_writer *w, const wv_tile *tile) {
  int bits = 0;
  put_bits(w, tile->maskBytes > 0, 1);
  if (tile->maskBytes == 0)
    return;
  while (bits < 32 && tile->maskBytes >> bits > 1)
    ++bits;
  put_bits(w, (uint32_t)bits, 5);
  put_bits(w, (uint32_t)(tile->maskBytes ^ (size_t)1 << bits), bits);
}

static void write_limits(header_writer *w, const wv_tile *tile) {
  const int sent = tile->minPixel != 1 || tile->maxPixel != 65535;
  put_bits(w, (uint32_t)sent, 1);
  if (sent) {
    put_bits(w, (uint32_t)tile->minPixel, 16);
    put_bits(w, (uint32_t)tile->maxPixel, 16);
  }
}

// The shift of every band for clouds of height 4, in 1/64 of a pixel, and the
// height of every block unless all have 4
static void write_alignment(header_writer *w, const wv_tile *tile) {
  const int rows = tile->paddedRows / 64, cols = tile->paddedCols / 64;
  int32_t v[2 * WV_MAX_BANDS];
  int flat = 1;
  if (!tile->aligned)
    return;
  for (int i = 0; i < 2 * tile->bands; ++i)
    v[i] = tile->shift[i / 2][i % 2];
  put_checked_vector(w, v, 2 * tile->bands, WV_MAX_SHIFT);
  for (int i = 0; i < rows * cols; ++i)
    flat &= tile->cloudHeight[i] == 4;
  put_bits(w, (uint32_t)flat, 1);
  if (!flat)
    put_grid(w, tile->cloudHeight, WV_MAX_CLOUD_HEIGHT + 1, rows, cols);
}

// How many low bits are 0 in all the weights but those of the center, 7 at most
static int common_zeros(const wv_tile *tile, int pixels) {
  uint32_t any = 1u << 7;
  for (int b = 0; b < tile->bands; ++b)
    for (int i = 0; i < tile->refs * pixels; ++i)
      any |= i % pixels == pixels / 2 ? 0 : (uint32_t)tile->refWeights[b][i];
  return wv_low_bit(any);
}

// The weight of the center pixel for every reference and band, and then the
// ones of the other pixels of the window without the zeros that all of them end
// with
static void write_ref_weights(header_writer *w, const wv_tile *tile) {
  const int pixels = tile->window * tile->window, center = pixels / 2;
  const int zeros = pixels > 1 ? common_zeros(tile, pixels) : 0;
  int32_t v[WV_MAX_WINDOW_PIXELS];
  for (int b = 0; b < tile->bands; ++b)
    if (wv_ref_weights_size(tile, b) > WV_MAX_REF_WEIGHTS)
      fail(w, WV_NO_FIT);
  for (int r = 0; r < tile->refs && pixels > 0; ++r) {
    for (int b = 0; b < tile->bands; ++b)
      v[b] = tile->refWeights[b][r * pixels + center];
    put_vector(w, v, tile->bands);
  }
  if (pixels > 1)
    put_bits(w, (uint32_t)zeros, 3);
  for (int b = 0; b < tile->bands && pixels > 1; ++b)
    for (int r = 0; r < tile->refs; ++r) {
      for (int i = 0; i < pixels - 1; ++i)
        v[i] =
            tile->refWeights[b][r * pixels + i + (i >= center)] / (1 << zeros);
      put_vector(w, v, pixels - 1);
    }
}

// How fine the angles of every row are, 0 or 2 to 11 bits
static void write_precisions(header_writer *w, const int *bits, int rows) {
  int before = 0;
  for (int k = 0; k < rows; ++k) {
    const int now = bits[k] > 0 ? bits[k] - 1 : 0;
    uint32_t count[WV_ANGLE_BITS];
    wv_precision_count(count, before);
    if (bits[k] < 0 || bits[k] == 1)
      fail(w, WV_NO_FIT);
    if (k > 0)
      put_counted(w, count, WV_ANGLE_BITS, now);
    else
      put_uniform(w, WV_ANGLE_BITS, now);
    before = now;
  }
}

static void write_rotations(header_writer *w, const wv_rotations *rotations,
                            int bands, int components) {
  const int rows = wv_min(components, bands - 1);
  int32_t v[WV_MAX_BANDS * WV_MAX_BANDS / 2];
  int n = 0;
  write_precisions(w, rotations->bits, rows);
  for (int k = 0; k < rows && w->status == WV_OK; ++k)
    for (int j = 0; j < bands - 1 - k && rotations->bits[k] > 0; ++j) {
      v[n++] = rotations->angle[k][j];
      if (wv_any_outside(&v[n - 1], 1, 1 << rotations->bits[k]))
        fail(w, WV_NO_FIT);
    }
  if (n > 0 && w->status == WV_OK)
    put_vector(w, v, n);
}

static void write_matrices(header_writer *w, const wv_tile *tile,
                           const wv_rotations *mix,
                           const wv_rotations (*classMix)[WV_MAX_CLASSES]) {
  put_uniform(w, tile->bands, tile->components - 1);
  put_counted(w, WV_CLASSES_COUNT, WV_MAX_CLASSES, tile->classes - 1);
  put_bits(w, tile->hasClassMix != 0, 1);
  if (tile->hasClassMix && tile->components != tile->bands)
    fail(w, WV_NO_FIT);
  if (w->status != WV_OK)
    return;
  write_rotations(w, mix, tile->bands, tile->components);
  for (int i = 0; i < 2 * tile->classes && tile->hasClassMix; ++i)
    write_rotations(w, &classMix[i / tile->classes][i % tile->classes],
                    tile->bands, tile->bands);
  if (tile->classes > 1)
    put_grid(w, tile->classMap, tile->classes, tile->paddedRows / 16,
             tile->paddedCols / 16);
}

static void write_filter_kinds(header_writer *w, const wv_tile *tile,
                               int depth) {
  uint32_t count[WV_FILTER_KINDS];
  const int kinds = wv_kind_count(count, depth);
  for (int c = 0; c < tile->components && wv_has_filter(tile, depth); ++c) {
    const int kind = tile->filterKind[depth][c];
    put_counted(w, count, kinds, kind);
    if (w->status == WV_OK)
      count[kind] += WV_KIND_ADDS;
  }
}

// The taps go for every activity of a filter that has its own
static void write_filters(header_writer *w, const wv_tile *tile) {
  const int taps = 24 + 3 * tile->crossPlanes;
  int32_t v[WV_FILTER_TAPS];
  int some = 0;
  for (int depth = 2; depth >= 0; --depth)
    write_filter_kinds(w, tile, depth);
  for (int c = 0; c < tile->components; ++c)
    some |= tile->filterKind[0][c];
  if (!some)
    return;
  put_bits(w, (uint32_t)tile->crossPlanes, 2);
  for (int c = 0; c < tile->components; ++c)
    for (int i = 0; i < wv_filter_activities(tile->filterKind[0][c]); ++i) {
      for (int j = 0; j < taps; ++j)
        v[j] = tile->filterTaps[c][i][j];
      put_sparse_vector(w, v, taps);
    }
}

// Every scale goes as its difference to a guess, d. Symbol 0 is a scale of 0, 1
// is d = 0, and 2, 3, 4 and 5 are d = 1, -1, 2 and -2. From 15 on the scale
// itself follows.
static void write_scales(header_writer *w, const wv_tile *tile) {
  const int subbands = 1 + 3 * tile->depths;
  const uint8_t *last = NULL; // of the component before that has levels
  for (int c = 0; c < tile->components; ++c) {
    const uint8_t *scale = tile->scale[c];
    int used = 0;
    for (int s = 0; s < subbands; ++s)
      used |= scale[s] != 0;
    put_symbol(w, wvt_scale[WVT_SCALE_HAS_LEVELS], 16, used);
    for (int s = 0; s < subbands && used; ++s) {
      const int d = scale[s] - wv_guess_scale(scale, last, s);
      const int symbol =
          scale[s] == 0 ? 0 : wv_min(1 + (d > 0 ? 2 * d - 1 : -2 * d), 15);
      put_symbol(w, wvt_scale[wv_scale_row(last, s, tile->depths)], 16, symbol);
      if (symbol == 15)
        put_bits(w, scale[s], 6);
    }
    last = used ? scale : last;
  }
}

static void write_fields(header_writer *w, const wv_tile *tile,
                         const wv_rotations *mix,
                         const wv_rotations (*classMix)[WV_MAX_CLASSES]) {
  put_bits(w, (uint32_t)tile->aligned, 1);
  if (tile->refs > 0)
    put_bits(w, (uint32_t)(tile->window + 1) / 2, 2);
  write_depths(w, tile);
  put_bits(w, (uint32_t)tile->stepIndex, 14);
  write_mask_size(w, tile);
  write_limits(w, tile);
  write_alignment(w, tile);
  write_ref_weights(w, tile);
  put_checked_vector(w, tile->mean, tile->bands, WV_MAX_MEAN);
  write_matrices(w, tile, mix, classMix);
  if (w->status != WV_OK)
    return;
  write_filters(w, tile);
  write_scales(w, tile);
}

// intervals to bytes

// Codes the list from its last interval to the first and returns the state that
// the reader begins with. An interval gives one word at most, so the words take
// the places of the intervals that are done, from *first to the end of the
// list.
static uint32_t code_list(header_writer *w, size_t *first) {
  uint32_t state = WV_RANS_ONE;
  size_t at = w->count;
  for (size_t i = w->count; i-- > 0;) {
    const uint32_t start = w->list[i].start, freq = w->list[i].freq;
    if (state >> 16 >= freq) { // the step would go over 32 bits
      w->list[--at].start = (uint16_t)state;
      state >>= 16;
    }
    state = (state / freq << 16) + state % freq + start;
  }
  *first = at;
  return state;
}

static uint8_t *put_word(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  return p + 2;
}

int wve_tile_header(uint8_t *dst, size_t room, size_t *size,
                    const wv_tile *tile, const wv_rotations *mix,
                    const wv_rotations (*classMix)[WV_MAX_CLASSES]) {
  header_writer w = {NULL, 0, 0, WV_OK};
  write_fields(&w, tile, mix, classMix);
  if (w.status == WV_OK) {
    size_t first;
    const uint32_t state = code_list(&w, &first);
    *size = 4 + 2 * (w.count - first);
    if (*size <= room) {
      dst = put_word(put_word(dst, state), state >> 16);
      for (size_t i = first; i < w.count; ++i)
        dst = put_word(dst, w.list[i].start);
    } else {
      w.status = WV_NO_FIT;
    }
  }
  free(w.list);
  return w.status;
}

int wve_refs_cost(double *bits, const wv_tile *tile) {
  header_writer w = {NULL, 0, 0, WV_OK};
  write_ref_weights(&w, tile);
  *bits = 0;
  for (size_t i = 0; i < w.count; ++i)
    *bits += 16 - log2(w.list[i].freq);
  free(w.list);
  return w.status;
}

void wve_rotations_matrix(int32_t (*out)[WV_MAX_BANDS],
                          const wv_rotations *rotations, int bands,
                          int components) {
  wv_rotations sent = *rotations;
  for (int k = 0; k < WV_MAX_BANDS; ++k) // a row without bits stays out
    if (sent.bits[k] == 0)
      memset(sent.angle[k], 0, sizeof(sent.angle[k]));
  wv_build_matrix(out, &sent, bands, components);
}
