// From levels to coefficients. A level counts steps of the quantizer and here
// it becomes samples again. When the tile has class matrices, the encoder wrote
// the three finest depths in other coordinates in every cell of 16 x 16 pixels,
// and this file also turns them back into components.
//
// The step of a subband is the one of the tile divided by the norm of the
// wavelet functions of the subband. An error of one step then costs the same in
// the pixels wherever it is. Outside the low band a level counts half a step,
// because the trellis has two quantizers, one for the whole steps and one for 0
// and those in between.

#include "synth.h"
#include "tables.h"

#include <string.h>

// What a level is worth, by depth, first for HL and LH and then for HH. It is a
// number and the bits that it goes down.
static const uint32_t high_step[WV_MAX_DEPTHS][2] = {
    {1505079753, 1756504917}, {1751575628, 1282872973},
    {1609910762, 1090348064}, {1599639584, 2138218518},
    {1611011906, 1081581452}, {1615296534, 1086576135},
    {1616474778, 1087965664}};
static const uint8_t high_shift[WV_MAX_DEPTHS][2] = {
    {12, 12}, {13, 12}, {14, 13}, {15, 15}, {16, 15}, {17, 16}, {18, 17}};
// The same for the low band, by the depths of the tile
static const uint32_t low_step[WV_MAX_DEPTHS] = {
    644821725, 597880157, 594262683, 598359517,
    599899194, 600322152, 600430417};
#define LOW_SHIFT 20 // and one more for every depth

// How the levels of a subband become coefficients. offset says where in its
// step a coefficient is most likely to be, in 1/64 of a level and with a sign.
// It depends on the magnitude, which is 1 or 2, 3 or 4, or more, and on the
// context, of which it takes bits 2 to 5 and in bit 6 the quantizer.
typedef struct {
  uint8_t offset[3][32];
  int64_t mul; // under 2^15
  int shift;
} level_step;

// Levels up to this many bits go through the vectors, where 64 times the level
// and its offset have to fit in 16 bits.
#define SHORT_LEVEL_BITS 9

typedef int32_t matrix[WV_MAX_BANDS][WV_MAX_BANDS];

// The matrices of all the classes. pairs has them again for the vectors, two
// entries of 16 bits in one number, those of the coded components 2 i and
// 2 i + 1, for component j and every class.
typedef struct {
  const matrix *entry; // [class][coded component][component], in 2^-14
  int32_t pairs[WV_MAX_BANDS / 2][WV_MAX_BANDS][WV_MAX_CLASSES];
} class_matrices;

// A slice of a subband, the rows that share a row of the class map
typedef struct {
  int32_t *coefficients; // the first component, the others are plane apart
  size_t plane;
  int rows, cols, components;
  int cellCols;           // columns that share a class
  const uint8_t *classes; // of the cells
} slice;

typedef struct {
  // n levels to coefficients in place. Returns the largest absolute one.
  uint32_t (*levels)(int32_t *levels, const uint8_t *contexts, size_t n,
                     const level_step *step);
  // Turns a slice into components. split is set when a coefficient may take
  // more than 16 bits, and peak gets the largest absolute one of every
  // component.
  void (*turn)(const slice *part, const class_matrices *matrices, int split,
               uint32_t peak[WV_MAX_BANDS]);
} kernels;

// steps

uint64_t wv_step_times(const wv_tile *tile, uint32_t constant) {
  // two to the power of 1/2, 1/4 and so on, in 2^-30
  static const uint32_t root[10] = {
      1518500250, 1276901417, 1170923762, 1121280436, 1097253708,
      1085434106, 1079572136, 1076653033, 1075196443, 1074468888};
  uint64_t part = 1u << 30;
  for (int i = 0; i < 10; ++i)
    if (tile->stepIndex >> (9 - i) & 1)
      part = (part * root[i] + (1u << 29)) >> 30;
  return part * constant;
}

static uint32_t scale_step(const wv_tile *tile, uint32_t constant, int shift) {
  return (uint32_t)(
      (wv_step_times(tile, constant) + ((uint64_t)1 << (shift - 1))) >> shift);
}

wv_dequant_step wv_high_step(const wv_tile *tile, int depth, int diagonal) {
  return (wv_dequant_step){scale_step(tile, high_step[depth][diagonal], 47),
                           high_shift[depth][diagonal]};
}

wv_dequant_step wv_low_step(const wv_tile *tile) {
  return (wv_dequant_step){scale_step(tile, low_step[tile->depths - 1], 30),
                           LOW_SHIFT + tile->depths};
}

static void set_level_step(level_step *out, const wv_tile *tile, int depth,
                           int diagonal) {
  const wv_dequant_step step = wv_high_step(tile, depth, diagonal);
  out->mul = step.mul;
  out->shift = step.shift;
  for (int size = 0; size < 3; ++size)
    for (int i = 0; i < 32; ++i)
      out->offset[size][i] = (uint8_t)wvt_offset[i >> 4][i & 15][size];
}

void wv_dequant_low(int32_t *low, const wv_tile *tile) {
  const size_t n = (size_t)tile->components *
                   (size_t)(tile->paddedRows >> tile->depths) *
                   (size_t)(tile->paddedCols >> tile->depths);
  const wv_dequant_step step = wv_low_step(tile);
  const uint64_t half = (uint64_t)1 << (step.shift - 1);
  for (size_t i = 0; i < n; ++i) {
    const uint64_t product = (uint64_t)(int64_t)low[i] * step.mul;
    low[i] = wv_low32((int64_t)(product + half) >> step.shift);
  }
}

// the kernels

static uint32_t levels_plain(int32_t *levels, const uint8_t *contexts, size_t n,
                             const level_step *step) {
  const int64_t half = (int64_t)1 << (step->shift - 1);
  uint32_t peak = 0;
  for (size_t i = 0; i < n; ++i) {
    if (levels[i] == 0)
      continue;
    const int64_t magnitude = wv_abs(levels[i]);
    const int size = magnitude < 3 ? 0 : magnitude < 5 ? 1 : 2;
    const int64_t fine =
        64 * magnitude + (int8_t)step->offset[size][contexts[i] >> 2 & 31];
    const int64_t v = (levels[i] < 0 ? -fine : fine) * step->mul;
    levels[i] = wv_low32((v + half) >> step->shift);
    peak = wv_abs(levels[i]) > peak ? wv_abs(levels[i]) : peak;
  }
  return peak;
}

static void turn_plain(const slice *part, const class_matrices *matrices,
                       int split, uint32_t peak[WV_MAX_BANDS]) {
  int32_t *row = part->coefficients;
  (void)split;
  for (int y = 0; y < part->rows; ++y, row += part->cols)
    for (int x = 0; x < part->cols; ++x) {
      const int32_t(*entry)[WV_MAX_BANDS] =
          matrices->entry[part->classes[x / part->cellCols]];
      int32_t coded[WV_MAX_BANDS];
      for (int i = 0; i < part->components; ++i)
        coded[i] = row[(size_t)i * part->plane + (size_t)x];
      for (int c = 0; c < part->components; ++c) {
        int64_t sum = 1 << 13;
        for (int i = 0; i < part->components; ++i)
          sum += (int64_t)entry[i][c] * coded[i];
        const int32_t v = (int32_t)(sum >> 14);
        row[(size_t)c * part->plane + (size_t)x] = v;
        peak[c] = wv_abs(v) > peak[c] ? wv_abs(v) : peak[c];
      }
    }
}

static const kernels plain = {levels_plain, turn_plain};

#define VEC_FILE "codecs/wavelet/decode/dequant_vec.h"
#include "codecs/wavelet/vec_each.h"
VEC_PICK(pick, kernels, path, plain)

// the subbands of a depth

static void set_matrices(class_matrices *out, const matrix *entry, int classes,
                         int components) {
  *out = (class_matrices){.entry = entry};
  for (int k = 0; k < classes; ++k)
    for (int c = 0; c < components; ++c)
      for (int i = 0; i < components; ++i)
        out->pairs[i / 2][c][k] =
            (int32_t)((uint32_t)out->pairs[i / 2][c][k] |
                      ((uint32_t)entry[k][i][c] & 0xffff) << (i % 2 * 16));
}

void wv_dequant_high(int32_t *levels, const uint8_t *contexts,
                     const wv_tile *tile, int depth, wv_peaks peak) {
  const int rows = tile->paddedRows >> (depth + 1);
  const int cols = tile->paddedCols >> (depth + 1);
  const size_t plane = (size_t)rows * (size_t)cols;
  const int hasClasses = tile->hasClassMix && depth < 3;
  const int sliceRows = wv_peak_rows(depth);
  const kernels *best = pick();
  level_step step[2];
  class_matrices matrices;
  for (int diagonal = 0; diagonal < 2; ++diagonal)
    set_level_step(&step[diagonal], tile, depth, diagonal);
  if (hasClasses)
    set_matrices(&matrices, (const matrix *)tile->classMix[depth == 0],
                 tile->classes, tile->components);
  for (int s = 0; s < 3; ++s)
    for (int y = 0; y < rows; y += sliceRows) {
      const size_t at =
          (size_t)(s * tile->components) * plane + (size_t)y * (size_t)cols;
      const slice part = {.coefficients = levels + at,
                          .plane = plane,
                          .rows = wv_min(rows - y, sliceRows),
                          .cols = cols,
                          .components = tile->components,
                          .cellCols = sliceRows,
                          .classes = tile->classMap +
                                     (size_t)(y / sliceRows) *
                                         (size_t)(tile->paddedCols / 16)};
      uint32_t top = 0, most[WV_MAX_BANDS] = {0};
      for (int c = 0; c < tile->components; ++c) {
        const size_t from = at + (size_t)c * plane;
        const uint32_t v =
            best->levels(levels + from, contexts + from,
                         (size_t)part.rows * (size_t)cols, &step[s == 2]);
        top = v > top ? v : top;
        most[c] = hasClasses ? 0 : v;
      }
      if (hasClasses && top > 0)
        best->turn(&part, &matrices, top > INT16_MAX, most);
      for (int c = 0; c < tile->components; ++c)
        peak[s][c][y / sliceRows] = most[c];
    }
}
