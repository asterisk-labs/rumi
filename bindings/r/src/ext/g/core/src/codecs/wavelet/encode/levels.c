// Writes the levels of a tile, the other side of decode/levels.c. trial.c calls
// wve_levels_write when the search is done with them, and wve_contexts during
// the search, because the value of a level depends on its context.
//
// Every strip of 128 columns has a payload of its own, and most of it is rANS.
// A coder of that kind keeps one number, the state. A symbol that comes f times
// in 4096 makes it 4096 / f times larger, so a common symbol adds little, and
// when it gets too large its low 16 bits go out as a word. The reader takes the
// steps back, the last one first. So the writer has to begin with the last
// symbol, although the chances of a symbol come from the levels before it. That
// takes two passes.
//
// The first pass, list_strip, goes in the order of the reader. It finds the
// context of every level and puts the number of its interval in a list. The
// second one, walk_back, takes the list from its end and makes the words.
//
// An interval is a symbol in a context, with its frequency f and the sum of the
// frequencies of the symbols before it. They are all in one table.
//
//      0 to 5119   the 16 symbols in the 320 rows of wvt_freq
//   5120 to 5247   a flag, 0 or 1, in its 64 contexts
//   5248 to 5311   the guess of a sign, right or wrong, by its 32 strengths
//
// The reader takes several symbols at once, so there are up to 32 states that
// take turns, the lanes. What it takes in one go is a batch, like the flags of
// half a row, and the first symbol of every batch is for lane 0.
//
// Bits that are 0 as often as 1 stay out of rANS. These raw bits are the low
// ones of large levels, the signs of the low band and the weights for the sign
// guesses. The words fill the payload from its start and the raw bits from its
// end, so the reader finds both.
//
// The file has the contexts first, then the list, the magnitudes, the signs, a
// high subband, the low band, the walk back and a strip. wve_levels_write is at
// the end.

#include "codecs/wavelet/decode/levels.h"
#include "encoder.h"
#include "sign_weights.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// Where the flags and the signs begin in the table of intervals
#define FLAG_INTERVALS (16 * (WVT_LOW + 64))
#define SIGN_INTERVALS (FLAG_INTERVALS + 2 * 64)
#define INTERVALS (SIGN_INTERVALS + 2 * 32)

typedef struct {
  wv_levels_job job;     // what the contexts and the guesses of signs need
  const int32_t *levels; // of the whole tile
  uint32_t interval[INTERVALS]; // frequency, the sum before it in the high half

  // What the first pass leaves for the second one
  uint16_t *list; // places of intervals in the order of the reader
  size_t listSize;
  uint16_t *batch; // how many of them go together
  size_t batches;
  uint8_t *raw; // the first ones are the last bytes of the payload
  size_t rawSize;
  uint64_t rawBits; // under 32 bits that are not in raw yet
  int rawCount;

  uint16_t *words; // of the second pass, at most one an interval

  int32_t *low;     // the low band as differences
  uint16_t *symbol; // half a row of intervals
  uint8_t *hasRaw;  // the levels of it with raw bits
  int16_t *guess;   // and its sums for the signs
  wve_sign_fit *signFit;
} level_writer;

// A subband of a component, with what its contexts look at
typedef struct {
  int component, subband;
  wv_context_planes planes;
  wv_context_weights weights;
  wv_neighbours neighbours; // of the row at work
} band_contexts;

// contexts

uint8_t wve_scale_of(uint64_t sum, size_t count) {
  if (sum == 0)
    return 0;
  return (uint8_t)wv_clamp(
      (int)nearbyint(2 * log2((double)sum / (double)count)) + WV_SCALE_UNIT, 1,
      63);
}

// The first level of component c in a subband
static const int32_t *first_level(const int32_t *levels,
                                  const wv_subband *shape, int c) {
  return levels + shape->levelStart +
         (size_t)c * (size_t)shape->rows * shape->levelStride;
}

static void start_contexts(band_contexts *band, const wv_levels_job *job, int c,
                           int s) {
  band->component = c;
  band->subband = s;
  band->planes = wv_find_context_planes(job, c, s);
  wv_set_context_weights(&band->weights, job->scale, job->tile->depths, c, s);
  // the sum over a parent begins with this, and without one it stays
  for (int i = 0; i < job->subband[s].cols; ++i)
    job->scratch.parentSum[i] = band->weights.bias;
}

// Sets the contexts of half of row y, with the quantizers that the states ask
// for, and what is expected of its octets. Goes through all the halves in
// order.
static void find_contexts(band_contexts *band, wv_levels_job *job, int y,
                          int odd, const uint8_t *states) {
  const wv_levels_scratch *scratch = &job->scratch;
  const int s = band->subband;
  if (!odd) {
    if (band->planes.parent && y % 2 == 0)
      wv_next_parent(job, &band->weights, &band->planes, s, y);
    wv_set_neighbours(&band->neighbours, job, &band->planes, s, y);
  }
  job->kernels->contexts(scratch->contexts[odd], scratch->octetSums, states,
                         &band->weights, &band->neighbours, odd,
                         wv_half_cols(&job->subband[s], odd));
}

// the contexts of a whole tile

// The part of the memory of the reader that they need
static size_t set_contexts_memory(wv_levels_scratch *scratch, uint8_t *base,
                                  size_t plane) {
  wv_arena arena = {base, 0};
  memset(scratch, 0, sizeof(*scratch));
  for (int i = 0; i < 3; ++i)
    scratch->clipped[i] = wv_arena_take(&arena, 2 * plane);
  for (int i = 0; i < 3; ++i)
    scratch->parentRows[i] = wv_arena_row(&arena, 2);
  scratch->parentSum = wv_arena_row(&arena, 4);
  scratch->octetSums = wv_arena_row(&arena, 4);
  for (int i = 0; i < 2; ++i)
    scratch->contexts[i] = wv_arena_row(&arena, 1);
  return arena.used;
}

// The even and the odd columns of a row, up to WV_CONTEXT_CLIP
static void split_row(uint16_t *restrict even, uint16_t *restrict odd,
                      const uint16_t *restrict magnitude, int cols) {
  for (int i = 0; i < cols / 2; ++i) {
    const uint16_t a = magnitude[2 * i], b = magnitude[2 * i + 1];
    even[i] = a < WV_CONTEXT_CLIP ? a : WV_CONTEXT_CLIP;
    odd[i] = b < WV_CONTEXT_CLIP ? b : WV_CONTEXT_CLIP;
  }
  if (cols & 1)
    even[cols / 2] = (uint16_t)wv_min(magnitude[cols - 1], WV_CONTEXT_CLIP);
}

static void fill_clipped(const wv_levels_job *job, const uint16_t *magnitude,
                         int c, int s) {
  const wv_subband *shape = &job->subband[s];
  uint16_t *row = job->scratch.clipped[c % 3] + shape->planeStart;
  for (int y = 0; y < shape->rows;
       ++y, magnitude += shape->levelStride, row += 2 * shape->halfStride) {
    split_row(row, row + shape->halfStride, magnitude, shape->cols);
    for (int odd = 0; odd < 2; ++odd) {
      const size_t n = (size_t)wv_half_cols(shape, odd);
      memset(row + (size_t)odd * shape->halfStride + n, 0,
             (shape->halfStride - n) * sizeof(*row));
    }
  }
}

// The quantizer that every column asks for goes to bit 6 of its context, and
// the levels move the states
static void add_quantizers(uint8_t *restrict context, uint8_t *restrict state,
                           const uint16_t *restrict magnitude, int cols) {
  for (int x = 0; x < cols; ++x) {
    context[x] |= (uint8_t)((state[x] & 1) << 6);
    state[x] = wv_next_state(state[x], magnitude[x]);
  }
}

static void write_contexts(uint8_t *to, wv_levels_job *job,
                           const uint16_t *magnitude, int c, int s) {
  const wv_subband *shape = &job->subband[s];
  uint8_t state[2 * WV_MAX_HALF_ROW] = {0};
  band_contexts band;
  start_contexts(&band, job, c, s);
  for (int y = 0; y < shape->rows;
       ++y, to += shape->levelStride, magnitude += shape->levelStride) {
    for (int odd = 0; odd < 2; ++odd)
      find_contexts(&band, job, y, odd, (const uint8_t *)wv_zeros);
    wv_join_bytes(to, job->scratch.contexts[0], job->scratch.contexts[1],
                  shape->cols);
    add_quantizers(to, state, magnitude, shape->cols);
  }
}

size_t wve_contexts_work(const wv_tile *tile) {
  wv_subband shape[WV_MAX_SUBBANDS];
  wv_levels_scratch scratch;
  return set_contexts_memory(&scratch, NULL, wv_set_subbands(shape, tile, 0)) +
         WV_ALIGN;
}

// Coefficients of a component in a subband
static size_t area_of(const wv_tile *tile, int s) {
  const int down = s ? tile->depths - (s - 1) / 3 : tile->depths;
  return (size_t)(tile->paddedRows >> down) *
         (size_t)(tile->paddedCols >> down);
}

static void set_high_scales(uint8_t (*scale)[WV_MAX_SUBBANDS],
                            const uint16_t *magnitude, const wv_tile *tile) {
  for (int s = 1; s < 1 + 3 * tile->depths; ++s) {
    const size_t area = area_of(tile, s);
    for (int c = 0; c < tile->components; ++c, magnitude += area) {
      uint64_t sum = 0;
      for (size_t i = 0; i < area; ++i)
        sum += magnitude[i];
      scale[c][s] = wve_scale_of(sum, area);
    }
  }
}

void wve_contexts(uint8_t *contexts, const uint16_t *magnitudes,
                  const wv_tile *tile, void *work) {
  const size_t low = (size_t)tile->components * area_of(tile, 0);
  uint8_t *base = wv_aligned(work);
  uint8_t scale[WV_MAX_BANDS][WV_MAX_SUBBANDS] = {{0}};
  set_high_scales(scale, magnitudes, tile);
  for (int x = 0; x < tile->paddedCols; x += WV_STRIP_COLS) {
    wv_levels_job job = {.tile = tile,
                         .kernels = wv_pick_level_kernels(),
                         .scale = (const uint8_t(*)[WV_MAX_SUBBANDS])scale};
    set_contexts_memory(&job.scratch, base,
                        wv_set_subbands(job.subband, tile, x));
    wv_clear_edges(&job);
    for (int c = 0; c < tile->components; ++c)
      for (int s = 1; s < 1 + 3 * tile->depths; ++s) {
        const wv_subband *shape = &job.subband[s];
        const size_t at = shape->levelStart - low +
                          (size_t)c * (size_t)shape->rows * shape->levelStride;
        fill_clipped(&job, magnitudes + at, c, s);
        if (scale[c][s])
          write_contexts(contexts + at, &job, magnitudes + at, c, s);
        for (int y = 0; y < shape->rows && scale[c][s] == 0; ++y)
          memset(contexts + at + (size_t)y * shape->levelStride, 0,
                 (size_t)shape->cols);
      }
  }
}

// the list and the raw bits

// The next intervals of the list, count of them, are one batch
static void end_batch(level_writer *w, int count) {
  if (count > 0)
    w->batch[w->batches++] = (uint16_t)count;
  w->listSize += (size_t)count;
}

static inline void put_raw(level_writer *w, uint32_t v, int bits) {
  w->rawBits |= (uint64_t)v << w->rawCount;
  w->rawCount += bits;
  if (w->rawCount < 32)
    return;
  for (int i = 0; i < 4; ++i)
    w->raw[w->rawSize++] = (uint8_t)(w->rawBits >> 8 * i);
  w->rawBits >>= 32;
  w->rawCount -= 32;
}

// A number from 1 on that may be large, in Exp-Golomb. As many zeros as it has
// bits under its highest one, a one and then those bits.
static void put_open(level_writer *w, uint32_t v) {
  const int bits = wv_high_bit(v);
  put_raw(w, 1u << bits, bits + 1);
  put_raw(w, v ^ 1u << bits, bits);
}

// Writes what is not in the symbol of a number and returns the symbol. The
// lowest bits are raw, and symbol 15 stands for all from 15 on.
static inline uint32_t put_rest(level_writer *w, uint32_t v, int rawBits) {
  const uint32_t symbol = v >> rawBits;
  if (symbol >= 15)
    put_open(w, symbol - 14);
  put_raw(w, v & ((1u << rawBits) - 1), rawBits);
  return wv_min_u32(symbol, 15);
}

// magnitudes

// The flags of the octets that need one. coded comes with 1 for the octets with
// levels. It leaves with 0 for the ones that end here, WV_BEHIND_FLAG for the
// others with a flag and 1 for the ones without.
static void write_flags(level_writer *w, int octets) {
  const uint32_t *expected = w->job.scratch.octetSums;
  uint8_t *coded = w->job.scratch.coded;
  uint16_t *to = w->list + w->listSize;
  int count = 0;
  for (int k = 0; k < octets; ++k) {
    const int hasFlag = expected[k] < WV_FLAG_LIMIT, some = coded[k] != 0;
    to[count] =
        (uint16_t)(FLAG_INTERVALS + 2 * wv_context_of(expected[k]) + some);
    count += hasFlag;
    coded[k] = (uint8_t)(hasFlag ? some * WV_BEHIND_FLAG : 1);
  }
  end_batch(w, count);
}

// Half a row of magnitudes. Returns whether one is not 0.
static int take_magnitudes(uint16_t *restrict magnitude,
                           const int32_t *restrict level, int n) {
  uint16_t any = 0;
  for (int i = 0; i < n; ++i) {
    const int32_t v = level[2 * i];
    magnitude[i] = (uint16_t)(v < 0 ? -v : v);
    any |= magnitude[i];
  }
  return any != 0;
}

// Moves the states on. Returns whether a level is not one of its quantizer,
// because the reader would take it for another one.
static int move_states(uint8_t *restrict state,
                       const uint16_t *restrict magnitude, int n) {
  uint8_t wrong = 0;
  for (int i = 0; i < n; ++i) {
    wrong |= (uint8_t)((magnitude[i] != 0) & (magnitude[i] ^ state[i]));
    state[i] = wv_next_state(state[i], magnitude[i]);
  }
  return wrong;
}

// The intervals of half a row, for the levels without raw bits, and which ones
// have them. Returns whether any has.
static int set_symbols(uint16_t *restrict symbol, uint8_t *restrict hasRaw,
                       const uint16_t *restrict magnitude,
                       const uint8_t *restrict context, int n) {
  uint8_t any = 0;
  for (int i = 0; i < n; ++i) {
    const uint16_t half = (uint16_t)((magnitude[i] + 1) >> 1);
    symbol[i] = (uint16_t)(context[i] << 4 | (half < 15 ? half : 15));
    hasRaw[i] = (half > 14) | (wv_raw_bits(context[i] & 63) > 0);
    any |= hasRaw[i];
  }
  return any;
}

// The magnitudes of half a row. The flags are one batch and the levels another
// one, whole octets, also when all of one is 0. Zeros have to follow the
// magnitudes, because the last octet may be shorter.
static void write_magnitudes(level_writer *w, int odd, int n) {
  const uint16_t *magnitude = w->job.scratch.magnitude[odd];
  const uint8_t *context = w->job.scratch.contexts[odd];
  uint8_t *coded = w->job.scratch.coded;
  const int octets = (n + WV_OCTET - 1) / WV_OCTET;
  uint16_t *to;
  int count = 0;
  if (n == 0)
    return;
  for (int k = 0; k < octets; ++k) {
    uint64_t v[2];
    memcpy(v, magnitude + WV_OCTET * k, sizeof(v));
    coded[k] = (v[0] | v[1]) != 0;
  }
  write_flags(w, octets);
  if (set_symbols(w->symbol, w->hasRaw, magnitude, context, n))
    for (int i = 0; i < n; ++i)
      if (w->hasRaw[i] && coded[i / WV_OCTET])
        w->symbol[i] = (uint16_t)((uint32_t)context[i] << 4 |
                                  put_rest(w, (magnitude[i] + 1u) >> 1,
                                           wv_raw_bits(context[i] & 63)));
  to = w->list + w->listSize;
  for (int k = 0; k < octets; ++k) {
    // the contexts behind a flag have rows of their own
    const uint16_t behind = (uint16_t)((coded[k] & WV_BEHIND_FLAG) << 4);
    for (int i = 0; i < WV_OCTET; ++i)
      to[count + i] = w->symbol[WV_OCTET * k + i] | behind;
    count += coded[k] ? WV_OCTET : 0;
  }
  end_batch(w, count - (coded[octets - 1] ? WV_OCTET * octets - n : 0));
}

// signs

// The worth of a guess for a level, as wv_sign_strength() has it
static uint32_t worth_of(uint32_t magnitude, int context) {
  return (wv_min_u32(magnitude, 64) << 9) * wvt_inverse[context & 63] >> 16;
}

// The interval of every sign in half a row, for a right guess or a wrong one
static void guess_signs(uint16_t *restrict symbol, int16_t *restrict guess,
                        const uint16_t *restrict magnitude,
                        const uint8_t *restrict context,
                        const int32_t *restrict level,
                        const wv_sign_inputs *inputs, int n) {
  memset(guess, 0, (size_t)n * sizeof(*guess));
  for (int j = 0; j < inputs->count; ++j) {
    const int8_t *restrict row = inputs->row[j];
    const int16_t weight = inputs->weight[j];
    for (int i = 0; i < n; ++i)
      guess[i] = (int16_t)(guess[i] + weight * row[i]);
  }
  for (int i = 0; i < n; ++i) {
    const int wrong = (guess[i] < 0) != (level[2 * i] < 0);
    const uint32_t strength =
        wv_sign_strength(guess[i], magnitude[i], context[i] & 63);
    symbol[i] = (uint16_t)(SIGN_INTERVALS + 2 * strength + (uint32_t)wrong);
  }
}

// The signs of half a row, a batch with those of the levels that are not 0
static void write_signs(level_writer *w, wv_sign_inputs *inputs,
                        const int32_t *level, int s, int y, int odd) {
  const wv_subband *shape = &w->job.subband[s];
  const uint16_t *magnitude = w->job.scratch.magnitude[odd];
  const int n = wv_half_cols(shape, odd);
  uint16_t *to = w->list + w->listSize;
  int count = 0;
  wv_set_sign_rows(inputs, shape, y);
  guess_signs(w->symbol, w->guess, magnitude, w->job.scratch.contexts[odd],
              level + odd, inputs, n);
  for (int i = 0; i < n; ++i) {
    to[count] = w->symbol[i];
    count += magnitude[i] != 0;
  }
  end_batch(w, count);
}

// The levels that every weight multiplies in half of row y, NULL where there
// are none
static void find_sign_rows(const int8_t *row[WVT_SIGN_TAPS],
                           const wv_sign_planes *planes,
                           const wv_subband *shape, int y, int odd) {
  for (int i = 0; i < WVT_SIGN_TAPS; ++i) {
    int8_t up; // rows over this one, -1 for one below
    const int8_t *first = wv_sign_input(planes, shape, odd, i, &up);
    const int inside = up < 0 ? y + 1 < shape->rows : y >= up;
    row[i] = first && inside ? first + 2 * (size_t)y * shape->halfStride : NULL;
  }
}

// Shows the signs of a subband to the fit. Returns whether its weights are
// worth sending.
static int fit_sign_weights(level_writer *w, int8_t weights[WVT_SIGN_TAPS],
                            band_contexts *band, const wv_sign_planes *planes) {
  wv_levels_job *job = &w->job;
  const wv_subband *shape = &job->subband[band->subband];
  const int32_t *level = first_level(w->levels, shape, band->component);
  wve_sign_fit *fit = w->signFit;
  wve_sign_fit_start(fit, planes);
  for (int y = 0; y < shape->rows; ++y, level += shape->levelStride)
    for (int odd = 0; odd < 2; ++odd) {
      const uint8_t *context = job->scratch.contexts[odd];
      const int8_t *row[WVT_SIGN_TAPS];
      find_contexts(band, job, y, odd, (const uint8_t *)wv_zeros);
      find_sign_rows(row, planes, shape, y, odd);
      for (int i = 0; i < wv_half_cols(shape, odd); ++i) {
        const int32_t v = level[2 * i + odd];
        if (v != 0)
          wve_sign_fit_add(fit, row, i, worth_of(wv_abs(v), context[i]), v < 0);
      }
    }
  return wve_sign_fit_solve(fit, weights);
}

// A bit says whether there are weights, NULL for none, and they go out as their
// differences to the usual ones
static void put_sign_weights(level_writer *w, const wv_sign_planes *planes,
                             const int8_t *weights) {
  put_raw(w, weights != NULL, 1);
  for (int i = 0; weights != NULL && i < WVT_SIGN_TAPS; ++i)
    if (wv_has_sign_input(planes, i)) {
      const uint32_t v = wve_zigzag(weights[i] - planes->weight[i]);
      put_open(w, (v >> WV_SIGN_FINE_BITS) + 1);
      put_raw(w, v & ((1u << WV_SIGN_FINE_BITS) - 1), WV_SIGN_FINE_BITS);
    }
}

// Chooses the weights for the signs of a subband, and writes them if it may
// have its own
static void set_sign_inputs(level_writer *w, wv_sign_inputs inputs[2],
                            band_contexts *band) {
  const int c = band->component, s = band->subband;
  wv_sign_planes planes;
  wv_find_sign_planes(&planes, &w->job, c, s);
  if (wv_may_have_sign_weights(&w->job, c, s)) {
    int8_t weights[WVT_SIGN_TAPS];
    const int pays = fit_sign_weights(w, weights, band, &planes);
    put_sign_weights(w, &planes, pays ? weights : NULL);
    if (pays)
      memcpy(planes.weight, weights, sizeof(weights));
  }
  for (int odd = 0; odd < 2; ++odd)
    wv_set_sign_inputs(&inputs[odd], &planes, &w->job.subband[s], odd);
}

// subbands

// Half a row of levels as the contexts and the sign guesses see them
static void clip_levels(uint16_t *restrict clipped, int8_t *restrict sign,
                        const int32_t *restrict level, int n) {
  for (int i = 0; i < n; ++i) {
    const int32_t v = level[2 * i], a = v < 0 ? -v : v;
    const int32_t top = v < WV_SIGN_CLIP ? v : WV_SIGN_CLIP;
    clipped[i] = (uint16_t)(a < WV_CONTEXT_CLIP ? a : WV_CONTEXT_CLIP);
    sign[i] = (int8_t)(top > -WV_SIGN_CLIP ? top : -WV_SIGN_CLIP);
  }
}

// Fills the planes that this subband and later ones look at. stride is from a
// row of levels to the next one.
static void fill_planes(const wv_levels_job *job, const int32_t *level,
                        size_t stride, int c, int s) {
  const wv_subband *shape = &job->subband[s];
  const size_t half = shape->halfStride;
  uint16_t *clipped = job->scratch.clipped[c % 3] + shape->planeStart;
  int8_t *sign =
      job->scratch.signLevels[c % (WV_SIGN_COMPONENTS + 1)] + shape->planeStart;
  for (int y = 0; y < shape->rows; ++y, level += stride)
    for (int odd = 0; odd < 2; ++odd, clipped += half, sign += half) {
      const size_t n = (size_t)wv_half_cols(shape, odd);
      clip_levels(clipped, sign, level + odd, (int)n);
      memset(clipped + n, 0, (half - n) * sizeof(*clipped));
      memset(sign + n, 0, half - n);
    }
}

// Every row has the magnitudes of its even columns, those of the odd ones and
// then the signs of both. Returns 0 when a level is of the wrong quantizer.
static int write_high(level_writer *w, int c, int s) {
  wv_levels_job *job = &w->job;
  const wv_subband *shape = &job->subband[s];
  const int32_t *level = first_level(w->levels, shape, c);
  band_contexts band;
  wv_sign_inputs inputs[2];
  int wrong = 0;
  fill_planes(job, level, shape->levelStride, c, s);
  start_contexts(&band, job, c, s);
  set_sign_inputs(w, inputs, &band);
  for (int odd = 0; odd < 2; ++odd)
    memset(job->scratch.states[odd], 0, WV_MAX_HALF_ROW);
  for (int y = 0; y < shape->rows; ++y, level += shape->levelStride) {
    int any = 0;
    for (int odd = 0; odd < 2; ++odd) {
      const int n = wv_half_cols(shape, odd);
      uint16_t *magnitude = job->scratch.magnitude[odd];
      uint8_t *states = job->scratch.states[odd];
      any |= take_magnitudes(magnitude, level + odd, n);
      memset(magnitude + n, 0, WV_OCTET * sizeof(*magnitude));
      find_contexts(&band, job, y, odd, states);
      write_magnitudes(w, odd, n);
      wrong |= move_states(states, magnitude, n);
    }
    for (int odd = 0; odd < 2 && any; ++odd)
      write_signs(w, &inputs[odd], level, s, y, odd);
  }
  return !wrong;
}

// The low band is smooth, so a level goes out as its difference to left + up -
// up left. to is NULL or gets them, *sum their sizes. Returns 0 for a value
// that the reader would refuse.
static int predict(int32_t *to, uint64_t *sum, const int32_t *level,
                   const wv_subband *shape) {
  for (int y = 0; y < shape->rows; ++y, level += shape->levelStride) {
    const int32_t *up = y ? level - shape->levelStride : NULL;
    for (int x = 0; x < shape->cols; ++x) {
      const int64_t v = (int64_t)level[x] - (x ? level[x - 1] : 0) -
                        (up ? up[x] : 0) + (x && up ? up[x - 1] : 0);
      if (level[x] < -WV_MAX_LOW || level[x] > WV_MAX_LOW || v < -WV_MAX_LOW ||
          v > WV_MAX_LOW)
        return 0;
      if (to != NULL)
        *to++ = (int32_t)v;
      *sum += (uint64_t)(v < 0 ? -v : v);
    }
  }
  return 1;
}

// Half a row of the low band. Returns 0 when a level is too large for the raw
// bits of its context.
static int write_low_half(level_writer *w, const int32_t *level, int odd,
                          int n) {
  const uint8_t *context = w->job.scratch.contexts[odd];
  uint8_t *coded = w->job.scratch.coded;
  const int octets = (n + WV_OCTET - 1) / WV_OCTET;
  uint16_t *to;
  int count = 0;
  memset(coded, 0, (size_t)octets);
  for (int i = 0; i < n; ++i)
    coded[i / WV_OCTET] |= level[2 * i] != 0;
  write_flags(w, octets);
  to = w->list + w->listSize;
  for (int i = 0; i < n; ++i)
    if (coded[i / WV_OCTET]) {
      const int rawBits = wv_low_band_raw_bits(context[i]);
      const uint32_t v = wv_abs(level[2 * i]);
      if (v >> rawBits >= (1u << WV_MAX_LEVEL_ZEROS) + 14)
        return 0;
      to[count++] = (uint16_t)(16 * (uint32_t)(WVT_LOW + context[i]) +
                               put_rest(w, v, rawBits));
    }
  end_batch(w, count);
  return 1;
}

// It has no trellis, and its signs are raw bits after both halves of a row
static int write_low(level_writer *w, int c) {
  wv_levels_job *job = &w->job;
  const wv_subband *shape = &job->subband[0];
  const int32_t *level = w->low;
  uint64_t sum = 0;
  band_contexts band;
  if (!predict(w->low, &sum, first_level(w->levels, shape, c), shape))
    return 0;
  fill_planes(job, level, (size_t)shape->cols, c, 0);
  start_contexts(&band, job, c, 0);
  for (int y = 0; y < shape->rows; ++y, level += shape->cols) {
    for (int odd = 0; odd < 2; ++odd) {
      find_contexts(&band, job, y, odd, (const uint8_t *)wv_zeros);
      if (!write_low_half(w, level + odd, odd, wv_half_cols(shape, odd)))
        return 0;
    }
    for (int x = 0; x < shape->cols; ++x)
      if (level[x] != 0)
        put_raw(w, level[x] < 0, 1);
  }
  return 1;
}

// a strip

// Returns 0 when the levels are not what a reader could give back
static int list_strip(level_writer *w) {
  const wv_levels_job *job = &w->job;
  w->listSize = w->batches = w->rawSize = 0;
  w->rawBits = 0;
  w->rawCount = 0;
  for (int c = 0; c < job->tile->components; ++c)
    for (int s = 0; s < 1 + 3 * job->tile->depths; ++s)
      if (job->scale[c][s] && !(s ? write_high(w, c, s) : write_low(w, c)))
        return 0;
  for (; w->rawCount > 0; w->rawCount -= 8, w->rawBits >>= 8)
    w->raw[w->rawSize++] = (uint8_t)w->rawBits;
  return 1;
}

// Codes the list from its last interval to the first and leaves the states that
// the reader begins with. The words go down from the end of their memory.
// Returns the first of them.
static uint16_t *walk_back(uint32_t state[WV_RANS_LANES], const level_writer *w,
                           int lanes) {
  const uint16_t *batch = w->list + w->listSize;
  uint16_t *word = w->words + w->listSize;
  for (int i = 0; i < lanes; ++i)
    state[i] = 65536; // the reader has to end with it
  for (size_t b = w->batches; b-- > 0;) {
    batch -= w->batch[b];
    for (int i = w->batch[b]; i-- > 0;) {
      const uint32_t interval = w->interval[batch[i]];
      const uint32_t freq = interval & 0xffff, start = interval >> 16;
      uint32_t x = state[i & (lanes - 1)];
      if (x >> 20 >= freq) { // the step would go over 32 bits
        *--word = (uint16_t)x;
        x >>= 16;
      }
      // the same as x / freq * 4096 + x % freq + start
      state[i & (lanes - 1)] = x + x / freq * (4096 - freq) + start;
    }
  }
  return word;
}

static uint8_t *put_number(uint8_t *p, uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i)
    *p++ = (uint8_t)(v >> 8 * i);
  return p;
}

// The states, the words and the raw bits. The format has four numbers of lanes,
// and *tag says which one it is. Every lane takes four bytes, so a strip with
// few words has few lanes. From which size on the next number is better is a
// choice of the writer, which counts the words with all the lanes.
static size_t write_payload(uint8_t *dst, size_t room, const level_writer *w,
                            uint32_t *tag) {
  static const int LANES[4] = {1, 4, 16, WV_RANS_LANES};
  static const size_t MOST_BYTES[3] = {1200, 4000, 16000};
  const uint16_t *end = w->words + w->listSize;
  uint32_t state[WV_RANS_LANES];
  const uint16_t *word = walk_back(state, w, WV_RANS_LANES);
  size_t size = 4 * WV_RANS_LANES + 2 * (size_t)(end - word);
  int lanes;
  for (*tag = 0; *tag < 3 && size > MOST_BYTES[*tag];)
    ++*tag;
  lanes = LANES[*tag];
  if (lanes < WV_RANS_LANES)
    word = walk_back(state, w, lanes);
  size = 4 * (size_t)lanes + 2 * (size_t)(end - word) + w->rawSize;
  if (size > room)
    return 0;
  for (int i = 0; i < lanes; ++i)
    dst = put_number(dst, state[i], 4);
  for (; word < end; ++word)
    dst = put_number(dst, *word, 2);
  for (size_t i = w->rawSize; i-- > 0;)
    *dst++ = w->raw[i];
  return size;
}

// The strip that starts at column x. Returns its size, 0 when it cannot be
// written.
static size_t write_strip(uint8_t *dst, size_t room, level_writer *w, int x,
                          uint32_t *tag) {
  wv_set_subbands(w->job.subband, w->job.tile, x);
  wv_clear_edges(&w->job);
  return list_strip(w) ? write_payload(dst, room, w, tag) : 0;
}

// the whole tile

// Adds the magnitudes to sum and returns the largest one
static uint32_t sum_levels(uint64_t *sum, const int32_t *level, int n) {
  uint32_t largest = 0;
  for (int i = 0; i < n; ++i) {
    const uint32_t a = wv_abs(level[i]);
    largest = a > largest ? a : largest;
    *sum += a;
  }
  return largest;
}

int wve_set_scales(wv_tile *tile, const int32_t *levels) {
  uint64_t sum[WV_MAX_BANDS][WV_MAX_SUBBANDS] = {{0}};
  memset(tile->scale, 0, sizeof(tile->scale));
  for (int x = 0; x < tile->paddedCols; x += WV_STRIP_COLS) {
    wv_subband subband[WV_MAX_SUBBANDS];
    wv_set_subbands(subband, tile, x);
    for (int c = 0; c < tile->components; ++c)
      for (int s = 0; s < 1 + 3 * tile->depths; ++s) {
        const wv_subband *shape = &subband[s];
        const int32_t *level = first_level(levels, shape, c);
        if (s == 0 && !predict(NULL, &sum[c][0], level, shape))
          return WV_NO_FIT;
        for (int y = 0; y < shape->rows && s > 0;
             ++y, level += shape->levelStride)
          if (sum_levels(&sum[c][s], level, shape->cols) > WV_MAX_LEVEL)
            return WV_NO_FIT;
      }
  }
  for (int c = 0; c < tile->components; ++c)
    for (int s = 0; s < 1 + 3 * tile->depths; ++s)
      tile->scale[c][s] = wve_scale_of(sum[c][s], area_of(tile, s));
  return WV_OK;
}

// The memory for the most that a strip may need. With base NULL it only counts.
static size_t set_memory(level_writer *w, uint8_t *base, const wv_tile *tile) {
  const size_t plane = wv_set_subbands(w->job.subband, tile, 0);
  const size_t components = (size_t)tile->components;
  const size_t levels = components * (size_t)tile->paddedRows *
                        (size_t)wv_min(tile->paddedCols, WV_STRIP_COLS);
  const size_t low =
      (size_t)w->job.subband[0].rows * (size_t)w->job.subband[0].cols;
  size_t halves = 0, intervals, rawBytes;
  wv_arena arena = {base, wv_set_levels_scratch(&w->job.scratch, base, plane)};
  for (int s = 0; s < 1 + 3 * tile->depths; ++s)
    halves += 2 * components * (size_t)w->job.subband[s].rows;
  // A level has a symbol and a sign, and an octet has a flag. Half a row may
  // end with a short octet, which is written as if it had all its levels.
  intervals = 2 * levels + levels / WV_OCTET + halves + WV_OCTET;
  // Under 4 bytes for a high level and 8 for a low one, under 64 for the sign
  // weights of a subband and the last 4 that are not full
  rawBytes =
      4 * levels + 4 * components * low + 64 * components * WV_MAX_SUBBANDS + 4;
  w->low = wv_arena_take(&arena, low * sizeof(*w->low));
  w->list = wv_arena_take(&arena, intervals * sizeof(*w->list));
  w->words = wv_arena_take(&arena, intervals * sizeof(*w->words));
  // of flags, magnitudes and signs
  w->batch = wv_arena_take(&arena, 3 * halves * sizeof(*w->batch));
  w->raw = wv_arena_take(&arena, rawBytes);
  w->symbol = wv_arena_take(&arena, WV_ROW_ROOM * sizeof(*w->symbol));
  w->hasRaw = wv_arena_take(&arena, WV_ROW_ROOM);
  w->guess = wv_arena_take(&arena, WV_ROW_ROOM * sizeof(*w->guess));
  w->signFit = wv_arena_take(&arena, sizeof(*w->signFit));
  return arena.used;
}

static void set_intervals(level_writer *w) {
  uint32_t *to = w->interval;
  for (int k = 0; k < WVT_LOW + 64; ++k)
    for (uint32_t i = 0, sum = 0; i < 16; sum += wvt_freq[k][i++])
      *to++ = wvt_freq[k][i] | sum << 16;
  for (int k = 0; k < 64 + 32; ++k) {
    const uint32_t first = k < 64 ? wvt_flag[k] : wvt_right[k - 64];
    *to++ = first;
    *to++ = (4096 - first) | first << 16;
  }
}

// Returns the memory of the writer, NULL when there is none
static uint8_t *start_writer(level_writer *w, const int32_t *levels,
                             const wv_tile *tile) {
  uint8_t *memory;
  memset(w, 0, sizeof(*w));
  memory = malloc(set_memory(w, NULL, tile) + WV_ALIGN);
  if (memory == NULL)
    return NULL;
  set_memory(w, wv_aligned(memory), tile);
  w->levels = levels;
  w->job.tile = tile;
  w->job.kernels = wv_pick_level_kernels();
  w->job.scale = tile->scale;
  set_intervals(w);
  return memory;
}

// The payloads of the strips follow a list of their sizes, with the tag of the
// lanes in the two highest bits
int wve_levels_write(uint8_t *dst, size_t room, size_t *size,
                     const int32_t *levels, const wv_tile *tile) {
  const size_t strips =
      ((size_t)tile->paddedCols + WV_STRIP_COLS - 1) / WV_STRIP_COLS;
  int status = WV_OK;
  level_writer w;
  uint8_t *memory;
  *size = 4 * strips;
  if (room < *size)
    return WV_NO_FIT;
  memory = start_writer(&w, levels, tile);
  if (memory == NULL)
    return WV_MEMORY;
  for (size_t i = 0; i < strips && status == WV_OK; ++i) {
    uint32_t tag;
    const size_t strip = write_strip(dst + *size, room - *size, &w,
                                     (int)i * WV_STRIP_COLS, &tag);
    if (strip > 0)
      put_number(dst + 4 * i, (uint32_t)strip | tag << 30, 4);
    else
      status = WV_NO_FIT;
    *size += strip;
  }
  free(memory);
  return status;
}
