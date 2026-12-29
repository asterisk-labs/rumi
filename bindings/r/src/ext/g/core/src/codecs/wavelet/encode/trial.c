// Codes a tile with one step and some matrices, and measures its error and its
// size. tile.c calls wve_code_trial for every choice that it wants to compare.
//
// 1. find_targets turns the bands into components and those into wavelet
//    coefficients in units of half a step. This is what the levels aim at.
// 2. search_levels lets trellis.c choose the levels.
// 3. synthesize makes the components again with the functions of the reader, so
//    the error is the one that the reader will have.
// 4. correct_targets takes that error back to the coefficients and adds a part
//    of it to the targets, and steps 2 and 3 run again. The wavelet is not
//    orthogonal, the reader rounds and filters its samples, and the holes do
//    not count. So the levels closest to the coefficients are not those with
//    the least error in the pixels, and a few rounds come closer to these.
// 5. The tile may get filters of its own, and then set_limits and write_tile
//    finish it.

#include "trial.h"
#include "algebra.h"
#include "codecs/wavelet/decode/synth.h"
#include "codecs/wavelet/decode/tables.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// Choices of the encoder. Other values give other tiles, also right.
#define FIRST_ROUND 0.36 // steps, a coefficient over .64 begins with a level
#define CORRECTION 0.8   // part of the error that goes to the targets
#define LIMIT_BITS 36    // price of the two limits of the pixels, 16 bits each

#define LARGEST_TARGET 32000 // half steps, the levels have 15 bits

// The low bands of a component at the full size, a half and a quarter have
// other units than the samples of the reader. A constant of 1 is 1 there at
// every size, and here it is 1 over these.
static const double LOW_UNIT[3] = {1, 0.5173198907172756, 0.23562230705186069};

typedef double matrix[WV_MAX_BANDS * WV_MAX_BANDS];

// What the steps of a trial share
typedef struct {
  const wve_variant *variant;
  wv_tile *tile;
  double halfStep;
  double bitCost;         // in squares of a pixel
  double pixelsPerSample; // the samples are those of the reader
  // size in pixels of a coefficient of 1, by order from the coarsest depth
  double gain[WV_MAX_DEPTHS + 1][3];
  size_t lowCount, highCount; // coefficients of all the components
  matrix toComponents;        // components x bands
  // For the coarser depths and for the finest one. fromClass has the matrices
  // of the reader by rows, which is the transpose of what the reader does.
  matrix toClass[2][WV_MAX_CLASSES], fromClass[2][WV_MAX_CLASSES];
} trial_job;

// steps

int wve_step_index(double step) {
  const double i = nearbyint(1024 * (log2(step) + 3));
  return i < 0 ? 0 : i > 16383 ? 16383 : (int)i;
}

static double step_of(int index) { return exp2(index / 1024. - 3); }

// Unit of the band means as they are sent, a power of two near a quarter step
static double mean_unit(double step) {
  return ldexp(1, wv_max((int)floor(log2(step)) - 2, -1));
}

// trials

int wve_trial_make(wve_trial *trial, const wve_source *source) {
  memset(trial, 0, sizeof(*trial));
  trial->bytes =
      malloc(wv_encode_bound(source->bands, source->rows, source->cols));
  return trial->bytes == NULL ? WV_MEMORY : WV_OK;
}

void wve_trial_free(wve_trial *trial) {
  free(trial->bytes);
  memset(trial, 0, sizeof(*trial));
}

void wve_trial_copy(wve_trial *to, const wve_trial *from) {
  uint8_t *bytes = to->bytes;
  *to = *from;
  to->bytes = bytes;
}

void wve_trial_step(wve_trial *trial, const wve_variant *variant, double step) {
  double unit;
  trial->tile.stepIndex = wve_step_index(step);
  trial->step = step_of(trial->tile.stepIndex);
  unit = mean_unit(trial->step);
  for (int b = 0; b < trial->tile.bands; ++b)
    trial->tile.mean[b] = (int32_t)nearbyint(variant->mean[b] / unit);
}

// memory

size_t wv_encode_bound(int bands, int rows, int cols) {
  const size_t paddedRows = (size_t)(rows + 63) / 64 * 64;
  const size_t paddedCols = (size_t)(cols + 63) / 64 * 64;
  return (size_t)bands * paddedRows * paddedCols * 5 + 65536;
}

// The most that the functions with a work argument take, for any of the
// variants with any number of depths and components. 0 without memory.
static size_t work_bytes(const wve_variant *variant, int variants) {
  const wve_source *source = variant->source;
  wv_tile *tile = malloc(sizeof(*tile));
  size_t most = 0;
  for (int i = 0; i < variants && tile != NULL; ++i) {
    *tile = variant[i].tile;
    tile->components = tile->bands;
    most = wv_max_size(most, wv_render_work(tile));
    for (tile->depths = wv_max_depths(source->paddedRows, source->paddedCols);
         tile->depths > 0; --tile->depths) {
      most = wv_max_size(most, wv_synth_work(tile));
      most = wv_max_size(most, wve_contexts_work(tile));
      most = wv_max_size(most, wve_trellis_work(tile));
    }
  }
  free(tile);
  return most;
}

// A line stays free after every array, so a vector may read past its end
static void *take(wv_arena *arena, size_t count, size_t bytes) {
  return wv_arena_take(arena, count * bytes + WV_ALIGN);
}

// Cuts the block for tiles of bands x area samples. With base NULL it only
// counts.
static size_t cut_buffers(wve_buffers *b, uint8_t *base, size_t bands,
                          size_t area, size_t work) {
  const size_t all = bands * area;
  wv_arena arena = {base, 0};
  b->components = take(&arena, all, sizeof(float));
  b->coef = take(&arena, all, sizeof(float));
  b->target = take(&arena, all, sizeof(float));
  b->magnitude = take(&arena, all, sizeof(float));
  b->half = take(&arena, all / 4, sizeof(float));
  b->quarter = take(&arena, all / 16, sizeof(float));
  b->error = take(&arena, all, sizeof(float));
  b->levels = take(&arena, all, sizeof(uint16_t));
  b->quantizers = take(&arena, all, 1);
  b->contexts = take(&arena, all, 1);
  b->weight = take(&arena, area, 1);
  b->lowLevels = take(&arena, all / 4, sizeof(int32_t));
  b->signedLevels = take(&arena, all, sizeof(int32_t));
  b->samples = take(&arena, all, sizeof(int32_t));
  b->smaller[0] = take(&arena, all / 4, sizeof(int32_t));
  b->smaller[1] = take(&arena, all / 4, sizeof(int32_t));
  b->work = take(&arena, work, 1);
  return arena.used;
}

int wve_buffers_make(wve_buffers *b, const wve_variant *variant, int variants) {
  const wve_source *source = variant->source;
  const size_t bands = (size_t)source->bands;
  const size_t work = work_bytes(variant, variants);
  memset(b, 0, sizeof(*b));
  if (work == 0)
    return WV_MEMORY;
  b->block = malloc(cut_buffers(b, NULL, bands, source->area, work) + WV_ALIGN);
  if (b->block == NULL)
    return WV_MEMORY;
  cut_buffers(b, wv_aligned(b->block), bands, source->area, work);
  b->room = wv_encode_bound(source->bands, source->rows, source->cols);
  return WV_OK;
}

void wve_buffers_free(wve_buffers *b) {
  free(b->block);
  memset(b, 0, sizeof(*b));
}

// the job

static void to_doubles(double *out, const int32_t (*sent)[WV_MAX_BANDS],
                       int rows, int cols) {
  for (int i = 0; i < rows; ++i)
    for (int j = 0; j < cols; ++j)
      out[i * cols + j] = sent[i][j] * 0x1p-14;
}

static void start_job(trial_job *job, wve_trial *trial,
                      const wve_variant *variant) {
  wv_tile *tile = &trial->tile;
  const int components = tile->components;
  matrix mix;
  job->variant = variant;
  job->tile = tile;
  job->halfStep = trial->step / 2;
  job->bitCost = WVE_BIT_PRICE * (job->halfStep * job->halfStep);
  job->pixelsPerSample = ldexp(1, -wv_pixel_shift(tile));
  to_doubles(mix, (const int32_t(*)[WV_MAX_BANDS])tile->mix, components,
             tile->bands);
  wve_analysis(job->toComponents, mix, components, tile->bands);
  for (int finest = 0; finest < 2 && tile->hasClassMix; ++finest)
    for (int i = 0; i < tile->classes; ++i) {
      to_doubles(job->fromClass[finest][i],
                 (const int32_t(*)[WV_MAX_BANDS])tile->classMix[finest][i],
                 components, components);
      wve_analysis(job->toClass[finest][i], job->fromClass[finest][i],
                   components, components);
    }
}

// Coefficients of all the components in one of the three subbands of a depth.
// The low band and the coarser depths have as many in all.
static size_t count_of(const wv_tile *tile, int depth) {
  return (size_t)tile->components * (size_t)(tile->paddedRows >> (depth + 1)) *
         (size_t)(tile->paddedCols >> (depth + 1));
}

// Takes the number of depths from the tile
static void set_depths(trial_job *job) {
  const wv_tile *tile = job->tile;
  wve_wave_gains(job->gain, tile->depths);
  job->lowCount = count_of(tile, tile->depths - 1);
  job->highCount = (size_t)tile->components * (size_t)tile->paddedRows *
                       (size_t)tile->paddedCols -
                   job->lowCount;
}

// bands to coefficients

static void add_row(float *restrict out, const float *restrict weight,
                    const float *restrict x, int n) {
  for (int i = 0; i < n; ++i)
    out[i] += weight[i] * x[i];
}

// Multiplies the components of a subband in place, in every cell of 16 x 16
// pixels by the matrix of its class. temp has room for a row of cells of all
// the components and for a row of weights.
static void turn_subband(float *x, const wv_tile *tile, const matrix *turn,
                         int rows, int cols, float *temp) {
  const int components = tile->components;
  const int cellRows = tile->paddedRows / 16, cellCols = tile->paddedCols / 16;
  const int side = cols / cellCols;
  const size_t stride = (size_t)cols, plane = (size_t)rows * stride;
  const size_t strip = (size_t)side * stride;
  float *weight = temp + (size_t)components * strip;
  for (int i = 0; i < cellRows; ++i) {
    const uint8_t *class = tile->classMap + (size_t)i * (size_t)cellCols;
    float *first = x + (size_t)i * strip;
    for (int c = 0; c < components; ++c)
      memcpy(temp + (size_t)c * strip, first + (size_t)c * plane,
             strip * sizeof(*temp));
    for (int to = 0; to < components; ++to) {
      float *out = first + (size_t)to * plane;
      for (size_t k = 0; k < strip; ++k)
        out[k] = 0;
      for (int c = 0; c < components; ++c) {
        const float *in = temp + (size_t)c * strip;
        for (int j = 0; j < cellCols; ++j) {
          const float v = (float)turn[class[j]][to * components + c];
          for (int k = 0; k < side; ++k)
            weight[j * side + k] = v;
        }
        for (int y = 0; y < side; ++y)
          add_row(out + (size_t)y * stride, weight, in + (size_t)y * stride,
                  cols);
      }
    }
  }
}

// The three finest depths have matrices by class. back takes the transpose of
// what the reader does.
static void turn_classes(float *coef, const trial_job *job, int back,
                         float *temp) {
  const wv_tile *tile = job->tile;
  if (!tile->hasClassMix)
    return;
  for (int depth = wv_min(tile->depths, 3) - 1; depth >= 0; --depth) {
    const int finest = depth == 0;
    const size_t count = count_of(tile, depth);
    for (int o = 0; o < 3; ++o)
      turn_subband(coef + (size_t)(1 + o) * count, tile,
                   back ? job->fromClass[finest] : job->toClass[finest],
                   tile->paddedRows >> (depth + 1),
                   tile->paddedCols >> (depth + 1), temp);
  }
}

// out = weight in. Returns the largest absolute value, found in 16 parts for
// the vectors.
static float scale(float *restrict out, const float *restrict in, float weight,
                   size_t n) {
  float part[16] = {0}, largest = 0;
  size_t i = 0;
  for (; i + 16 <= n; i += 16)
    for (size_t k = 0; k < 16; ++k) {
      const float v = in[i + k] * weight, a = fabsf(v);
      out[i + k] = v;
      part[k] = a > part[k] ? a : part[k];
    }
  for (; i < n; ++i) {
    out[i] = in[i] * weight;
    largest = fabsf(out[i]) > largest ? fabsf(out[i]) : largest;
  }
  for (size_t k = 0; k < 16; ++k)
    largest = part[k] > largest ? part[k] : largest;
  return largest;
}

// High coefficients in half steps of the pixels they make, so a coefficient
// counts times its gain. One of the way back has its gain twice, and is divided
// by it. Returns the largest one.
static float to_half_steps(float *out, const float *coef, const trial_job *job,
                           int back) {
  const wv_tile *tile = job->tile;
  float largest = 0;
  coef += job->lowCount;
  for (int depth = tile->depths - 1; depth >= 0; --depth) {
    const size_t count = count_of(tile, depth);
    for (int o = 0; o < 3; ++o, out += count, coef += count) {
      const double gain = job->gain[tile->depths - depth][o];
      const double weight =
          back ? 1 / (gain * job->halfStep) : gain / job->halfStep;
      const float a = scale(out, coef, (float)weight, count);
      largest = a > largest ? a : largest;
    }
  }
  return largest;
}

// High coefficients that make less than limit in the pixels go to 0
static void drop_small(float *coef, const wv_tile *tile, int depths,
                       double limit) {
  double gain[WV_MAX_DEPTHS + 1][3];
  wve_wave_gains(gain, depths);
  coef += count_of(tile, depths - 1); // the low bands
  for (int depth = depths - 1; depth >= 0; --depth) {
    const size_t count = count_of(tile, depth);
    for (int o = 0; o < 3; ++o, coef += count) {
      const float least = (float)(limit / gain[depths - depth][o]);
      for (size_t i = 0; i < count; ++i)
        coef[i] = fabsf(coef[i]) > least ? coef[i] : 0;
    }
  }
}

// A sample that no pixel with data needs may have any value, so it gets one
// that costs few bits. Every round drops the small coefficients and takes what
// comes back for these samples alone. The limit falls from 100 steps to one,
// which is about what the levels drop.
static int fill_unneeded(const trial_job *job, int rounds, wve_buffers *b) {
  const wv_tile *tile = job->tile;
  const uint8_t *needed = job->variant->needed;
  const size_t area = (size_t)tile->paddedRows * (size_t)tile->paddedCols;
  const int depths = wv_min(tile->depths, 6);
  if (memchr(needed, 0, area) == NULL)
    return WV_OK;
  for (int i = 0; i < rounds; ++i) {
    const double left = 1 - i / (rounds * .75);
    int status = wve_wave(b->coef, b->components, tile->components,
                          tile->paddedRows, tile->paddedCols, depths);
    if (status != WV_OK)
      return status;
    drop_small(b->coef, tile, depths,
               2 * job->halfStep * pow(100, left > 0 ? left : 0));
    status = wve_wave_back(b->error, b->coef, tile->components,
                           tile->paddedRows, tile->paddedCols, depths);
    if (status != WV_OK)
      return status;
    for (int c = 0; c < tile->components; ++c) {
      float *x = b->components + (size_t)c * area;
      const float *filled = b->error + (size_t)c * area;
      for (size_t k = 0; k < area; ++k)
        x[k] = needed[k] ? x[k] : filled[k];
    }
  }
  return WV_OK;
}

// The means are those of the header, so what they lose stays in the components
static void take_components(const trial_job *job, wve_buffers *b) {
  const wv_tile *tile = job->tile;
  const size_t area = job->variant->source->area;
  const double unit = mean_unit(2 * job->halfStep);
  wve_apply(b->components, area, job->toComponents, tile->components,
            tile->bands, job->variant->signal, area, area);
  for (int c = 0; c < tile->components; ++c) {
    const double *row = job->toComponents + c * tile->bands;
    float *x = b->components + (size_t)c * area;
    double mean = 0;
    for (int k = 0; k < tile->bands; ++k)
      mean += row[k] * tile->mean[k] * unit;
    for (size_t i = 0; i < area; ++i)
      x[i] -= (float)mean;
  }
}

// Sets the targets, the low levels and the size of the largest target
static int find_targets(const trial_job *job, const wve_effort *effort,
                        wve_buffers *b, float *largest) {
  const wv_tile *tile = job->tile;
  const double lowWeight = job->gain[0][0] / (2 * job->halfStep);
  int status = WV_OK;
  take_components(job, b);
  if (job->variant->needed != NULL && effort->fillRounds)
    status = fill_unneeded(job, effort->fillRounds, b);
  if (status == WV_OK)
    status = wve_wave_low(b->coef, b->half, b->quarter, b->components,
                          tile->components, tile->paddedRows, tile->paddedCols,
                          tile->depths);
  if (status != WV_OK)
    return status;
  turn_classes(b->coef, job, 0, b->error);
  *largest = to_half_steps(b->target, b->coef, job, 0);
  for (size_t i = 0; i < job->lowCount; ++i)
    b->lowLevels[i] = (int32_t)lrint(b->coef[i] * lowWeight);
  return WV_OK;
}

// A tile with very large coarse coefficients gets fewer depths
static int find_depths(trial_job *job, const wve_effort *effort,
                       wve_buffers *b) {
  for (;; --job->tile->depths) {
    float largest = 0;
    int status;
    set_depths(job);
    status = find_targets(job, effort, b, &largest);
    if (status != WV_OK || largest <= LARGEST_TARGET)
      return status;
    if (job->tile->depths == 1)
      return WV_NO_FIT;
  }
}

// levels

static void take_magnitudes(float *restrict magnitude,
                            const float *restrict target, size_t n) {
  for (size_t i = 0; i < n; ++i)
    magnitude[i] = fabsf(target[i]);
}

// The first sweep needs levels around the ones that it chooses. These are all
// even, as if there was no trellis.
static void set_first_levels(uint16_t *restrict level,
                             const float *restrict magnitude, size_t n) {
  for (size_t i = 0; i < n; ++i)
    level[i] =
        (uint16_t)(2 * (int32_t)(magnitude[i] * .5f + (float)FIRST_ROUND));
}

static void search_levels(const trial_job *job, int sweeps, wve_buffers *b) {
  for (int i = 0; i < sweeps; ++i)
    wve_trellis(b->levels, b->quantizers, b->magnitude, job->tile, b->work);
  wve_contexts(b->contexts, b->levels, job->tile, b->work);
}

static void add_signs(int32_t *restrict out, const uint16_t *restrict level,
                      const float *restrict target, size_t n) {
  for (size_t i = 0; i < n; ++i)
    out[i] = target[i] < 0 ? -(int32_t)level[i] : level[i];
}

static void set_signed_levels(const trial_job *job, wve_buffers *b) {
  memcpy(b->signedLevels, b->lowLevels, job->lowCount * sizeof(*b->lowLevels));
  add_signs(b->signedLevels + job->lowCount, b->levels, b->target,
            job->highCount);
}

// the way of the reader

static void to_unit(float *restrict out, const float *restrict in, float weight,
                    size_t n) {
  for (size_t i = 0; i < n; ++i)
    out[i] = in[i] * weight;
}

// The constant filters of a depth, which take z to the low bands that the
// components have at that size
static int choose_filters(const trial_job *job, wve_buffers *b, int32_t *z,
                          int depth) {
  wv_tile *tile = job->tile;
  const int rows = tile->paddedRows >> depth, cols = tile->paddedCols >> depth;
  const uint8_t *hasData = job->variant->source->hasData;
  to_unit(b->error, depth == 1 ? b->half : b->quarter,
          (float)(LOW_UNIT[depth] / job->pixelsPerSample),
          (size_t)tile->components * (size_t)rows * (size_t)cols);
  for (int y = 0; y < rows && hasData != NULL; ++y)
    for (int x = 0; x < cols; ++x)
      b->weight[(size_t)y * (size_t)cols + (size_t)x] =
          hasData[((size_t)y * (size_t)tile->paddedCols + (size_t)x) << depth];
  return wve_choose_constant_filters(z, b->error, hasData ? b->weight : NULL,
                                     tile, depth);
}

// Samples of twice the size from low and the levels of a depth, which begin at
// place first and are lost
static void double_size(int32_t *to, const int32_t *low, const trial_job *job,
                        wve_buffers *b, size_t first, int depth) {
  const wv_tile *tile = job->tile;
  const int rows = tile->paddedRows >> (depth + 1);
  const int cols = tile->paddedCols >> (depth + 1);
  const size_t area = (size_t)rows * (size_t)cols;
  uint32_t(*peak)[WV_MAX_BANDS][WV_PEAK_SLICES] =
      (uint32_t(*)[WV_MAX_BANDS][WV_PEAK_SLICES])b->work;
  void *work = (uint8_t *)b->work + WV_ROUND_UP(sizeof(wv_peaks));
  wv_dequant_high(b->signedLevels + first,
                  b->contexts + (first - job->lowCount), tile, depth, peak);
  for (int c = 0; c < tile->components; ++c) {
    const int32_t *high[3];
    const uint32_t *highPeak[3];
    for (int o = 0; o < 3; ++o) {
      high[o] = b->signedLevels + first + (size_t)o * count_of(tile, depth) +
                (size_t)c * area;
      highPeak[o] = peak[o][c];
    }
    wv_wave_up(to + (size_t)c * 4 * area, low + (size_t)c * area, high,
               highPeak, wv_peak_rows(depth), rows, cols, depth == 0, work);
  }
}

// The levels to b->samples, as the reader has them before its filters of the
// full size. Sets the scales and the constant filters of the tile.
static int synthesize(const trial_job *job, wve_buffers *b) {
  wv_tile *tile = job->tile;
  const int32_t *low = b->signedLevels;
  size_t first = job->lowCount;
  int status;
  set_signed_levels(job, b);
  status = wve_set_scales(tile, b->signedLevels);
  if (status != WV_OK)
    return status;
  memset(tile->filterKind, 0, sizeof(tile->filterKind));
  tile->crossPlanes = 0;
  wv_dequant_low(b->signedLevels, tile);
  for (int depth = tile->depths - 1; depth >= 0 && status == WV_OK; --depth) {
    int32_t *to = depth == 0 ? b->samples : b->smaller[(depth - 1) & 1];
    double_size(to, low, job, b, first, depth);
    if (depth > 0 && wv_has_filter(tile, depth))
      status = choose_filters(job, b, to, depth);
    first += 3 * count_of(tile, depth);
    low = to;
  }
  return status;
}

// Components to bands, in place
static void to_bands(const trial_job *job, wve_buffers *b) {
  wv_mix(b->samples, job->tile, job->variant->prediction);
  if (job->tile->aligned)
    wv_unalign(b->samples, job->tile, b->work);
}

// the way back

static void subtract(float *restrict error, const float *restrict x,
                     const int32_t *restrict samples, float pixelsPerSample,
                     size_t n) {
  for (size_t i = 0; i < n; ++i)
    error[i] = x[i] - (float)samples[i] * pixelsPerSample;
}

// Every band has its own holes, and there is no error in them or in the padding
static void drop_holes(float *error, const wve_source *source) {
  const size_t rows = (size_t)source->rows, cols = (size_t)source->cols;
  const size_t paddedCols = (size_t)source->paddedCols;
  for (int b = 0; b < source->bands; ++b)
    for (size_t y = 0; y < (size_t)source->paddedRows; ++y) {
      float *row = error + (size_t)b * source->area + y * paddedCols;
      const size_t used = y < rows ? cols : 0;
      if (source->holes != NULL && y < rows) {
        const uint8_t *hole = source->holes + ((size_t)b * rows + y) * cols;
        for (size_t x = 0; x < cols; ++x)
          row[x] = hole[x] ? 0 : row[x];
      }
      for (size_t x = used; x < paddedCols; ++x)
        row[x] = 0;
    }
}

// The error of the pixels as coefficients of the components, in b->coef. The
// samples are lost, their memory is for the components.
static int take_error_back(const trial_job *job, wve_buffers *b) {
  const wve_source *source = job->variant->source;
  const wv_tile *tile = job->tile;
  float *components = (float *)(void *)b->samples;
  int status = WV_OK;
  to_bands(job, b);
  subtract(b->error, source->values, b->samples, (float)job->pixelsPerSample,
           (size_t)source->bands * source->area);
  if (source->hasData != NULL)
    drop_holes(b->error, source);
  if (tile->aligned)
    status = wve_align(b->error, tile);
  if (status != WV_OK)
    return status;
  wve_apply(components, source->area, job->toComponents, tile->components,
            tile->bands, b->error, source->area, source->area);
  status = wve_wave_adjoint(b->coef, components, tile->components,
                            tile->paddedRows, tile->paddedCols, tile->depths);
  if (status == WV_OK)
    turn_classes(b->coef, job, 1, b->error);
  return status;
}

// A target is now the value that the reader gives to its level and a part of
// the error that is left there
static void move_targets(const trial_job *job, wve_buffers *b,
                         const float *error) {
  for (size_t i = 0; i < job->highCount; ++i) {
    const int level = b->levels[i], context = b->contexts[i] & 63;
    const int quantizer = b->contexts[i] >> 6 & 1;
    const int size = level < 3 ? 0 : level < 5 ? 1 : 2;
    const float offset =
        (float)wvt_offset[quantizer][context >> 2][size] * .015625f;
    const float value = level ? (float)level + offset : 0;
    b->target[i] =
        (b->target[i] < 0 ? -value : value) + (float)CORRECTION * error[i];
  }
}

static int correct_targets(const trial_job *job, wve_buffers *b) {
  const double lowWeight = CORRECTION / (job->gain[0][0] * 2 * job->halfStep);
  const int status = take_error_back(job, b);
  if (status != WV_OK)
    return status;
  to_half_steps(b->magnitude, b->coef, job, 1);
  move_targets(job, b, b->magnitude);
  take_magnitudes(b->magnitude, b->target, job->highCount);
  // without holes the low band is as good as its rounding lets it be
  if (job->variant->source->hasData != NULL)
    for (size_t i = 0; i < job->lowCount; ++i)
      b->lowLevels[i] =
          (int32_t)lrint(b->lowLevels[i] + b->coef[i] * lowWeight);
  return WV_OK;
}

static int choose_levels(const trial_job *job, const wve_effort *effort,
                         wve_buffers *b) {
  int status;
  take_magnitudes(b->magnitude, b->target, job->highCount);
  set_first_levels(b->levels, b->magnitude, job->highCount);
  memset(b->quantizers, 0, job->highCount);
  search_levels(job, effort->sweeps, b);
  status = synthesize(job, b);
  for (int i = 0; i < effort->rounds && status == WV_OK; ++i) {
    status = correct_targets(job, b);
    if (status != WV_OK)
      break;
    search_levels(job, effort->roundSweeps, b);
    status = synthesize(job, b);
  }
  return status;
}

// the end

// Filters of the full size for this tile. A sample without data has no error,
// so it takes the one that is there.
static int fit_own_filters(const trial_job *job, wve_buffers *b) {
  const wve_source *source = job->variant->source;
  const size_t all = (size_t)job->tile->components * source->area;
  to_unit(b->error, b->components, (float)(1 / job->pixelsPerSample), all);
  for (size_t i = 0; i < all && source->hasData != NULL; ++i)
    if (!source->hasData[i % source->area])
      b->error[i] = (float)b->samples[i];
  return wve_fit_own_filters(b->samples, b->error, job->tile,
                             job->halfStep / job->pixelsPerSample);
}

// Adds the squared errors of a row, with the pixels in the limits of the format
// and in those of the tile. A pixel is 2^shift samples.
static void add_errors(int64_t sum[2], const int32_t *restrict samples,
                       const uint16_t *restrict pixels, int shift, int lowest,
                       int highest, int n) {
  const int down = shift > 0 ? shift : 0, up = shift < 0 ? -shift : 0;
  const int32_t half = down ? 1 << (down - 1) : 0;
  int64_t format = 0, own = 0;
  for (int i = 0; i < n; ++i) {
    const int32_t v = (int32_t)((uint32_t)(samples[i] + half) << up) >> down;
    int32_t a = v < 1 ? 1 : v > 65535 ? 65535 : v;
    int32_t b = v < lowest ? lowest : v > highest ? highest : v;
    a = pixels[i] ? a - pixels[i] : 0;
    b = pixels[i] ? b - pixels[i] : 0;
    format += (int64_t)a * a;
    own += (int64_t)b * b;
  }
  sum[0] += format;
  sum[1] += own;
}

// The reader keeps its pixels in the limits of the format, 1 to 65535, or in
// those of this tile when it sends them. They go when they save more error than
// their bits cost. With the finest steps they always go, because a GPU needs
// them to know that its sums fit in 32 bits.
static void set_limits(wve_trial *trial, const trial_job *job,
                       const wve_buffers *b) {
  const wve_source *source = job->variant->source;
  const int shift = wv_pixel_shift(job->tile);
  int64_t sum[2] = {0, 0};
  int own;
  for (int k = 0; k < source->bands; ++k)
    for (int y = 0; y < source->rows; ++y)
      add_errors(sum,
                 b->samples + (size_t)k * source->area +
                     (size_t)y * (size_t)source->paddedCols,
                 source->pixels +
                     ((size_t)k * (size_t)source->rows + (size_t)y) *
                         (size_t)source->cols,
                 shift, source->minPixel, source->maxPixel, source->cols);
  own = shift > 8 || (double)(sum[0] - sum[1]) >= job->bitCost * LIMIT_BITS;
  job->tile->minPixel = own ? source->minPixel : 1;
  job->tile->maxPixel = own ? source->maxPixel : 65535;
  trial->sse = (double)sum[own];
}

// The header, the mask and the levels
static int write_tile(wve_trial *trial, const trial_job *job, wve_buffers *b) {
  const wv_tile *tile = job->tile;
  size_t at, size;
  int status;
  set_signed_levels(job, b);
  status =
      wve_tile_header(trial->bytes, b->room, &at, tile, &trial->mix,
                      (const wv_rotations(*)[WV_MAX_CLASSES])trial->classMix);
  if (status != WV_OK)
    return status;
  if (tile->maskBytes > b->room - at)
    return WV_NO_FIT;
  if (tile->maskBytes > 0)
    memcpy(trial->bytes + at, job->variant->source->maskBytes, tile->maskBytes);
  at += tile->maskBytes;
  status = wve_levels_write(trial->bytes + at, b->room - at, &size,
                            b->signedLevels, tile);
  trial->size = at + size;
  return status;
}

int wve_code_trial(wve_trial *trial, const wve_variant *variant,
                   const wve_effort *effort, wve_buffers *b) {
  trial_job *job = malloc(sizeof(*job));
  int status;
  if (job == NULL)
    return WV_MEMORY;
  start_job(job, trial, variant);
  status = find_depths(job, effort, b);
  if (status == WV_OK)
    status = choose_levels(job, effort, b);
  if (status == WV_OK && effort->ownFilters)
    status = fit_own_filters(job, b);
  if (status == WV_OK) {
    to_bands(job, b);
    set_limits(trial, job, b);
    status = write_tile(trial, job, b);
    trial->cost = trial->sse + job->bitCost * 8 * (double)trial->size;
  }
  free(job);
  return status;
}
