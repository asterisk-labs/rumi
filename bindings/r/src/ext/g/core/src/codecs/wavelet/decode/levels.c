// Reads the levels of a tile. wv_decode calls wv_levels_read, which is at the
// end of the file and runs what is above it.
//
// A tile is cut in strips of 128 columns that know nothing of each other. Each
// one has a payload of its own, with the words of a rANS coder forward from its
// start and raw bits backward from its end. rANS keeps a state of 32 bits. A
// symbol is found in the low 12 bits, the state shrinks by what the symbol was
// worth, and takes 16 new bits when it falls under 2^16.
//
// Half a row of a subband takes these steps.
//
//   1. context.c says how large every level should be, its context.
//   2. The levels go in octets, eight side by side. An octet that should be
//      almost empty has a flag, and when it is empty it goes no further.
//   3. The other levels have a symbol, chosen with the context.
//   4. Large ones go on in raw bits, and the trellis makes them even or odd.
//   5. When both halves have their magnitudes, each level that is not 0 has its
//      sign guessed from the levels around it, and a choice says if that holds.
//
// The low band goes in the same way, but it has no trellis, its signs are raw
// and its values are differences.

#include "levels.h"
#include "common/simd.h"

#include <stdatomic.h>
#include <string.h>

#define SLOT_BITS 12 // the frequencies of a symbol add up to 2^12
#define SLOTS (1 << SLOT_BITS)
#define LEAST_STATE 65536u // a state under this takes a word

#define OPEN_SYMBOL 15      // stands for itself and for all that is larger
#define MOST_WEIGHT_ZEROS 6 // of the code of a weight for the signs
// Half a magnitude stops here, where the level is over WV_MAX_LEVEL
#define MOST_HALF 16384

// words and raw bits

static uint32_t read_word(wv_rans *rans) {
  uint32_t word = 0;
  if (rans->wordsAt + 2 <= rans->size)
    word = rans->src[rans->wordsAt] | (uint32_t)rans->src[rans->wordsAt + 1]
                                          << 8;
  rans->wordsAt += 2;
  return word;
}

// The raw bits when fewer than eight bytes are left, zeros follow them
static uint64_t peek_last(const wv_rans *rans, size_t used) {
  uint64_t v = 0;
  for (size_t i = 0; used + i < rans->size; ++i)
    v |= (uint64_t)rans->src[rans->size - 1 - used - i] << 8 * i;
  return v;
}

// The raw bits from bit at on, the first one lowest. At least 57 are there.
// They run back from the end of the payload.
static inline uint64_t peek(const wv_rans *rans, size_t at) {
  const size_t used = at >> 3;
  const uint8_t *p;
  uint64_t v;
  if (used + 8 > rans->size)
    return peek_last(rans, used) >> (at & 7);
  p = rans->src + rans->size - used - 8;
  v = (uint64_t)p[0] << 56 | (uint64_t)p[1] << 48 | (uint64_t)p[2] << 40 |
      (uint64_t)p[3] << 32 | (uint64_t)p[4] << 24 | (uint64_t)p[5] << 16 |
      (uint64_t)p[6] << 8 | p[7];
  return v >> (at & 7);
}

static int read_raw_bit(wv_rans *rans) {
  return peek(rans, rans->rawBits++) & 1;
}

// A symbol and the raw bits behind it. The open symbol goes on with an
// Exp-Golomb code, zeros up to a one and then as many bits as zeros. After that
// come the low bits of any symbol.
static uint32_t finish_symbol(wv_rans *rans, uint32_t symbol, int lowBits) {
  const uint64_t raw = peek(rans, rans->rawBits);
  int used = 0;
  if (symbol == OPEN_SYMBOL) {
    const int zeros = wv_low_bit(raw | 1u << WV_MAX_LEVEL_ZEROS);
    used = zeros < WV_MAX_LEVEL_ZEROS ? zeros + 1 : zeros;
    symbol +=
        (1u << zeros | ((uint32_t)(raw >> used) & ((1u << zeros) - 1))) - 1;
    used += zeros;
  }
  rans->rawBits += (size_t)(used + lowBits);
  return symbol << lowBits | ((uint32_t)(raw >> used) & ((1u << lowBits) - 1));
}

// The words and the raw bits that were read do not overlap
static int is_inside(const wv_rans *rans) {
  return rans->wordsAt + (rans->rawBits + 7) / 8 <= rans->size;
}

// rANS symbols. Symbol i of a batch uses lane i modulo the lanes.

static void set_state(wv_rans *rans, int lane, uint32_t x) {
  rans->state[lane] = x < LEAST_STATE ? x << 16 | read_word(rans) : x;
}

// Reads a symbol by going through its frequencies
static int search_symbol(wv_rans *rans, int lane, const uint16_t *freq) {
  const uint32_t x = rans->state[lane];
  uint32_t slot = x & (SLOTS - 1);
  int symbol = 0;
  while (slot >= freq[symbol])
    slot -= freq[symbol++];
  set_state(rans, lane, freq[symbol] * (x >> SLOT_BITS) + slot);
  return symbol;
}

// The bucket of the slot of a state. Rare symbols are at the end of the slots,
// so the buckets get finer there. It is the distance to the last slot as a
// small float, with two bits after its highest one.
static int bucket_of(uint32_t x) {
  const uint32_t left = (~x & (SLOTS - 1)) | 1;
  const int octave = wv_high_bit(left);
  return 4 * octave + (int)((left << 2 >> octave) & 3);
}

void wv_build_buckets(wv_bucket buckets[WV_HIGH_CONTEXTS * WV_BUCKETS]) {
  int first[WV_BUCKETS], last[WV_BUCKETS] = {0}; // slots of every bucket
  for (int slot = SLOTS - 1; slot >= 0; --slot)
    first[bucket_of((uint32_t)slot)] = slot;
  for (int slot = 0; slot < SLOTS; ++slot)
    last[bucket_of((uint32_t)slot)] = slot;
  memset(buckets, 0, WV_HIGH_CONTEXTS * WV_BUCKETS * sizeof(*buckets));
  for (int row = 0; row < WV_HIGH_CONTEXTS; ++row) {
    const uint16_t *freq = wvt_freq[row];
    int symbol = 0, end = freq[0]; // the slot after this symbol
    if (end == 0)
      continue; // in an octet with a flag no context is this high
    for (int i = WV_BUCKETS - 1; i >= 0; --i) { // from slot 0 on
      wv_bucket *bucket = buckets + row * WV_BUCKETS + i;
      if (last[i] == 0)
        continue;
      while (first[i] >= end)
        end += freq[++symbol];
      const int next = symbol < OPEN_SYMBOL ? freq[symbol + 1] : 0;
      bucket->split = (uint16_t)end;
      bucket->second = (uint16_t)(symbol + 1);
      if (last[i] < end + next) {
        bucket->firstSize = freq[symbol];
        bucket->secondSize = (uint16_t)next;
      }
    }
  }
}

// The first thread that decodes leaves the tables for the others. One that
// comes while they are copied uses its own.
static const wv_level_tables *get_tables(wv_level_tables *own) {
  enum { NONE, COPYING, READY };
  static wv_level_tables shared;
  static _Atomic int state;
  int seen = atomic_load_explicit(&state, memory_order_acquire);
  if (seen == READY)
    return &shared;
  wv_build_buckets(own->buckets);
  wv_build_mask_tables(own);
  if (seen == NONE && atomic_compare_exchange_strong(&state, &seen, COPYING)) {
    shared = *own;
    atomic_store_explicit(&state, READY, memory_order_release);
  }
  return own;
}

static void read_symbols_plain(wv_rans *rans, const uint8_t *context,
                               uint8_t *symbol, int n) {
  for (int i = 0; i < n; ++i) {
    const int lane = i & (rans->lanes - 1);
    const uint32_t x = rans->state[lane], slot = x & (SLOTS - 1);
    const wv_bucket *bucket =
        rans->tables->buckets + context[i] * WV_BUCKETS + bucket_of(x);
    const int second = slot >= bucket->split;
    const uint32_t size = second ? bucket->secondSize : bucket->firstSize;
    if (size == 0) {
      symbol[i] = (uint8_t)search_symbol(rans, lane, wvt_freq[context[i]]);
      continue;
    }
    symbol[i] = (uint8_t)(bucket->second - !second);
    set_state(rans, lane,
              size * (x >> SLOT_BITS) + slot - bucket->split +
                  (second ? 0 : bucket->firstSize));
  }
}

static void read_binary_plain(wv_rans *rans, const uint16_t *chance,
                              uint8_t *symbol, int n) {
  for (int i = 0; i < n; ++i) {
    const int lane = i & (rans->lanes - 1);
    const uint32_t x = rans->state[lane], slot = x & (SLOTS - 1);
    const uint32_t zero = chance[i];
    const int one = slot >= zero;
    symbol[i] = one ? 255 : 0;
    set_state(rans, lane,
              one ? (SLOTS - zero) * (x >> SLOT_BITS) + slot - zero
                  : zero * (x >> SLOT_BITS) + slot);
  }
}

// magnitudes

// Says which octets have levels, in coded. It is 0 for an empty one, 1 for one
// that has no flag, and WV_BEHIND_FLAG for one whose flag said that it is not
// empty. Returns how many have levels.
static int read_flags(wv_levels_job *job, int octets) {
  const wv_levels_scratch *scratch = &job->scratch;
  const uint8_t *flag = scratch->packed;
  int flags = 0, some = 0;
  for (int k = 0; k < octets; ++k) {
    const uint32_t sum = scratch->octetSums[k];
    scratch->chance[flags] = wvt_flag[wv_context_of(sum) & 63];
    flags += sum < WV_FLAG_LIMIT;
  }
  job->kernels->binary(&job->rans, scratch->chance, scratch->packed, flags);
  for (int k = 0; k < octets; ++k) {
    const int hasFlag = scratch->octetSums[k] < WV_FLAG_LIMIT;
    scratch->coded[k] = (uint8_t)(hasFlag ? *flag & WV_BEHIND_FLAG : 1);
    flag += hasFlag;
    some += scratch->coded[k] != 0;
  }
  return some;
}

// The contexts of the octets that have levels, without gaps. An octet behind a
// flag has the bit WV_BEHIND_FLAG in all of them.
static void pack_contexts(uint8_t *to, const uint8_t *context,
                          const uint8_t *coded, int octets) {
  for (int k = 0; k < octets; ++k) {
    uint64_t octet;
    memcpy(&octet, context + WV_OCTET * k, WV_OCTET);
    octet |= (coded[k] & WV_BEHIND_FLAG) * (UINT64_MAX / 255); // in each byte
    memcpy(to, &octet, WV_OCTET);
    to += coded[k] ? WV_OCTET : 0;
  }
}

// The way back for the symbols, with zeros in the empty octets
static void unpack_symbols(uint8_t *symbol, const uint8_t *from,
                           const uint8_t *coded, int octets) {
  for (int k = 0; k < octets; ++k) {
    uint64_t octet;
    memcpy(&octet, from, WV_OCTET);
    octet = coded[k] ? octet : 0;
    memcpy(symbol + WV_OCTET * k, &octet, WV_OCTET);
    from += coded[k] ? WV_OCTET : 0;
  }
}

// The symbols of half a row, 0 in the empty octets. The entropy coder only sees
// the other octets.
static void read_half_symbols(wv_levels_job *job, const uint8_t *context,
                              int n) {
  wv_levels_scratch *scratch = &job->scratch;
  const int octets = (n + WV_OCTET - 1) / WV_OCTET;
  const int some = read_flags(job, octets);
  const uint8_t *coded = scratch->coded;
  // how much shorter than the others the last octet is
  const int shorter = coded[octets - 1] ? WV_OCTET * octets - n : 0;
  uint8_t *packed = scratch->packed, *packedSymbols = packed + WV_ROW_ROOM;
  if (some == octets && !memchr(coded, WV_BEHIND_FLAG, (size_t)octets)) {
    job->kernels->symbols(&job->rans, context, scratch->symbols, n);
    return;
  }
  pack_contexts(packed, context, coded, octets);
  job->kernels->symbols(&job->rans, packed, packedSymbols,
                        WV_OCTET * some - shorter);
  unpack_symbols(scratch->symbols, packedSymbols, coded, octets);
}

static void read_magnitudes_plain(wv_rans *rans, uint16_t *magnitude,
                                  uint16_t *clipped, uint8_t *state, int *peak,
                                  const uint8_t *symbol, const uint8_t *context,
                                  int n) {
  for (int i = 0; i < n; ++i) {
    const int lowBits = wv_raw_bits(context[i] & 63);
    const int quantizer = state[i] & 1;
    uint32_t half = symbol[i];
    int v;
    if (half == OPEN_SYMBOL || lowBits > 0)
      half = wv_min_u32(finish_symbol(rans, half, lowBits), MOST_HALF);
    v = (int)(2 * half) - (quantizer & (half != 0));
    magnitude[i] = (uint16_t)v;
    clipped[i] = (uint16_t)(v < WV_CONTEXT_CLIP ? v : WV_CONTEXT_CLIP);
    state[i] = wv_next_state(state[i], v);
    *peak = v > *peak ? v : *peak;
  }
}

// signs

static int guess_signs_plain(uint16_t *chance, uint8_t *flip, uint8_t *mask,
                             const uint16_t *magnitude, const uint8_t *context,
                             const wv_sign_inputs *inputs, int n,
                             const wv_level_tables *tables) {
  int count = 0;
  (void)tables;
  memset(mask, 0, (size_t)(n + 7) / 8);
  for (int i = 0; i < n; ++i) {
    int sum = 0;
    if (magnitude[i] == 0)
      continue;
    for (int j = 0; j < inputs->count; ++j)
      sum += inputs->weight[j] * inputs->row[j][i];
    sum = (int16_t)sum;
    mask[i / 8] |= (uint8_t)(1 << i % 8);
    flip[count] = sum < 0 ? 255 : 0;
    chance[count++] =
        wvt_right[wv_sign_strength(sum, magnitude[i], context[i] & 63)];
  }
  return count;
}

static void apply_signs_plain(int32_t *levels, uint16_t *const magnitude[2],
                              int8_t *signLevels, const uint8_t *symbol,
                              const uint8_t *flip, const uint8_t *mask, int odd,
                              int cols, const wv_level_tables *tables) {
  (void)tables;
  for (int i = 0; i < (cols + !odd) / 2; ++i) {
    int32_t v = magnitude[odd][i];
    if (mask[i / 8] >> i % 8 & 1)
      v = *symbol++ ^ *flip++ ? -v : v;
    levels[2 * i + odd] = v;
    signLevels[i] = (int8_t)wv_clamp(v, -WV_SIGN_CLIP, WV_SIGN_CLIP);
  }
}

// The weights that a subband brings for its signs, as differences to the fitted
// ones. A difference has an Exp-Golomb code and three low bits, and an odd one
// is under 0.
static void read_sign_weights(wv_levels_job *job, wv_sign_planes *planes, int c,
                              int s) {
  if (!wv_may_have_sign_weights(job, c, s) || !read_raw_bit(&job->rans))
    return;
  for (int i = 0; i < WVT_SIGN_TAPS; ++i)
    if (wv_has_sign_input(planes, i)) {
      const uint64_t raw = peek(&job->rans, job->rans.rawBits);
      const int zeros = wv_low_bit(raw | 1u << MOST_WEIGHT_ZEROS);
      uint32_t code = (1u << zeros |
                       ((uint32_t)(raw >> (zeros + 1)) & ((1u << zeros) - 1))) -
                      1;
      code = code << WV_SIGN_FINE_BITS | ((uint32_t)(raw >> (2 * zeros + 1)) &
                                          ((1u << WV_SIGN_FINE_BITS) - 1));
      job->rans.rawBits += (size_t)(2 * zeros + 1 + WV_SIGN_FINE_BITS);
      planes->weight[i] =
          (int8_t)wv_clamp(planes->weight[i] + (code & 1 ? -(int)(code / 2) - 1
                                                         : (int)(code / 2)),
                           -127, 127);
    }
}

// The signs of half of row y. levels is the whole row.
static void read_signs(wv_levels_job *job, const wv_sign_planes *planes,
                       wv_sign_inputs *inputs, int32_t *levels, int s, int y,
                       int odd) {
  const wv_subband *subband = &job->subband[s];
  const wv_levels_scratch *scratch = &job->scratch;
  const wv_level_tables *tables = job->rans.tables;
  const int n = wv_half_cols(subband, odd);
  int8_t *signLevels =
      planes->self + (2 * (size_t)y + (size_t)odd) * subband->halfStride;
  int count;
  wv_set_sign_rows(inputs, subband, y);
  count = job->kernels->guess_signs(scratch->chance, scratch->guesses,
                                    scratch->nonZero, scratch->magnitude[odd],
                                    scratch->contexts[odd], inputs, n, tables);
  job->kernels->binary(&job->rans, scratch->chance, scratch->symbols, count);
  job->kernels->apply_signs(levels, scratch->magnitude, signLevels,
                            scratch->symbols, scratch->guesses,
                            scratch->nonZero, odd, subband->cols, tables);
  memset(signLevels + n, 0, subband->halfStride - (size_t)n);
}

// a subband that is not the low band

// The magnitudes of half of row y
static void read_half(wv_levels_job *job, const wv_context_weights *weights,
                      const wv_neighbours *around, int *peak, int c, int s,
                      int y, int odd) {
  const wv_subband *subband = &job->subband[s];
  const wv_levels_scratch *scratch = &job->scratch;
  uint16_t *magnitude = scratch->magnitude[odd];
  uint16_t *clipped = scratch->clipped[c % 3] + subband->planeStart +
                      (2 * (size_t)y + (size_t)odd) * subband->halfStride;
  uint8_t *context = scratch->contexts[odd], *state = scratch->states[odd];
  const int n = wv_half_cols(subband, odd);
  job->kernels->contexts(context, scratch->octetSums, state, weights, around,
                         odd, n);
  read_half_symbols(job, context, n);
  job->kernels->magnitudes(&job->rans, magnitude, clipped, state, peak,
                           scratch->symbols, context, n);
  memset(clipped + n, 0, (subband->halfStride - (size_t)n) * 2);
  memset(magnitude + n, 0, 2 * WV_ROW_GAP); // a vector looks past the end
}

static int read_high(wv_levels_job *job, int c, int s) {
  const wv_subband *subband = &job->subband[s];
  const wv_context_planes planes = wv_find_context_planes(job, c, s);
  const wv_levels_scratch *scratch = &job->scratch;
  const size_t start = subband->levelStart +
                       (size_t)c * (size_t)subband->rows * subband->levelStride;
  uint8_t *contexts = job->contexts + start;
  int32_t *levels = job->levels + start;
  wv_context_weights weights;
  wv_neighbours around;
  wv_sign_planes signs;
  wv_sign_inputs inputs[2];
  wv_set_context_weights(&weights, job->scale, job->tile->depths, c, s);
  wv_find_sign_planes(&signs, job, c, s);
  read_sign_weights(job, &signs, c, s);
  for (int odd = 0; odd < 2; ++odd) {
    wv_set_sign_inputs(&inputs[odd], &signs, subband, odd);
    memset(scratch->states[odd], 0, WV_MAX_HALF_ROW);
  }
  for (int i = 0; i < subband->cols; ++i)
    scratch->parentSum[i] = weights.bias; // it stays so without a parent
  for (int y = 0; y < subband->rows; ++y) {
    int peak = 0;
    if (planes.parent && y % 2 == 0)
      wv_next_parent(job, &weights, &planes, s, y);
    wv_set_neighbours(&around, job, &planes, s, y);
    for (int odd = 0; odd < 2; ++odd)
      read_half(job, &weights, &around, &peak, c, s, y, odd);
    if (peak > WV_MAX_LEVEL)
      return WV_CORRUPT;
    if (peak == 0) {
      memset(levels, 0, (size_t)subband->cols * 4);
      memset(signs.self + 2 * (size_t)y * subband->halfStride, 0,
             2 * subband->halfStride);
    } else {
      read_signs(job, &signs, &inputs[0], levels, s, y, 0);
      read_signs(job, &signs, &inputs[1], levels, s, y, 1);
    }
    wv_join_bytes(contexts, scratch->contexts[0], scratch->contexts[1],
                  subband->cols);
    levels += subband->levelStride;
    contexts += subband->levelStride;
  }
  return WV_OK;
}

// the same work in vectors

static const wv_level_kernels plain = {wv_contexts_plain, read_symbols_plain,
                                       read_binary_plain, read_magnitudes_plain,
                                       guess_signs_plain, apply_signs_plain};

#if GEOZL_SIMD_HAS_NEON || GEOZL_SIMD_X86
static const uint16_t column16[16] = {0, 1, 2,  3,  4,  5,  6,  7,
                                      8, 9, 10, 11, 12, 13, 14, 15};
static const uint8_t column8[16] = {0, 1, 2,  3,  4,  5,  6,  7,
                                    8, 9, 10, 11, 12, 13, 14, 15};
static const uint8_t powers[16] = {1, 2, 4, 8, 16, 32};
static const uint8_t powers_down[16] = {128, 64, 32, 16, 8, 4, 2, 1};
#endif

#define VEC_FILE "codecs/wavelet/decode/levels_vec.h"
#include "codecs/wavelet/vec_each.h"
VEC_PICK(pick, wv_level_kernels, path, plain)

const wv_level_kernels *wv_pick_level_kernels(void) { return pick(); }

// the low band, which is small and stays in plain C

// The magnitudes of half a row. levels is the whole row.
static void read_low_half(wv_levels_job *job, const wv_neighbours *around,
                          const wv_context_weights *weights, uint16_t *clipped,
                          int32_t *levels, int odd, int n) {
  const wv_levels_scratch *scratch = &job->scratch;
  const uint8_t *context = scratch->lowContexts;
  int count = 0;
  wv_contexts_plain(scratch->lowContexts, scratch->octetSums,
                    (const uint8_t *)wv_zeros, weights, around, odd, n);
  read_flags(job, (n + 7) / 8);
  for (int i = 0; i < n; ++i)
    if (scratch->coded[i / WV_OCTET])
      scratch->symbols[i] =
          (uint8_t)search_symbol(&job->rans, count++ & (job->rans.lanes - 1),
                                 wvt_freq[WVT_LOW + context[i]]);
  for (int i = 0; i < n; ++i) {
    uint32_t v = 0;
    if (scratch->coded[i / WV_OCTET])
      v = finish_symbol(&job->rans, scratch->symbols[i],
                        wv_low_band_raw_bits(context[i]));
    clipped[i] = (uint16_t)wv_min_u32(v, WV_CONTEXT_CLIP);
    levels[2 * i + odd] = (int32_t)wv_min_u32(v, WV_MAX_LOW);
  }
}

// What was read is how far each value is from left + above - above left
static int undo_differences(int32_t *levels, const wv_subband *subband) {
  for (int y = 0; y < subband->rows; ++y, levels += subband->levelStride) {
    const int32_t *above = y ? levels - subband->levelStride : NULL;
    for (int x = 0; x < subband->cols; ++x) {
      const int64_t v = (int64_t)levels[x] + (x ? levels[x - 1] : 0) +
                        (above ? above[x] : 0) -
                        (x && above ? above[x - 1] : 0);
      if (v < -WV_MAX_LOW || v > WV_MAX_LOW)
        return WV_CORRUPT;
      levels[x] = (int32_t)v;
    }
  }
  return WV_OK;
}

static int read_low(wv_levels_job *job, int c) {
  const wv_subband *subband = &job->subband[0];
  const wv_context_planes planes = wv_find_context_planes(job, c, 0);
  int32_t *const start =
      job->levels + subband->levelStart +
      (size_t)c * (size_t)subband->rows * subband->levelStride;
  int32_t *levels = start;
  wv_context_weights weights;
  wv_neighbours around;
  wv_set_context_weights(&weights, job->scale, job->tile->depths, c, 0);
  for (int i = 0; i < subband->cols; ++i)
    job->scratch.parentSum[i] = weights.bias;
  for (int y = 0; y < subband->rows; ++y, levels += subband->levelStride) {
    wv_set_neighbours(&around, job, &planes, 0, y);
    for (int odd = 0; odd < 2; ++odd) {
      const int n = wv_half_cols(subband, odd);
      uint16_t *clipped = job->scratch.clipped[c % 3] + subband->planeStart +
                          (2 * (size_t)y + (size_t)odd) * subband->halfStride;
      read_low_half(job, &around, &weights, clipped, levels, odd, n);
      memset(clipped + n, 0, (subband->halfStride - (size_t)n) * 2);
    }
    for (int x = 0; x < subband->cols; ++x)
      if (levels[x] != 0 && read_raw_bit(&job->rans))
        levels[x] = -levels[x];
  }
  return undo_differences(start, subband);
}

// a strip

size_t wv_levels_work(const wv_tile *tile) {
  wv_subband subband[WV_MAX_SUBBANDS];
  wv_levels_scratch scratch;
  const size_t plane = wv_set_subbands(subband, tile, 0); // the widest strip
  return WV_ALIGN + wv_set_levels_scratch(&scratch, NULL, plane);
}

// A subband with a scale of 0 has no levels and takes no bytes
static int read_subband(wv_levels_job *job, int c, int s) {
  const wv_subband *subband = &job->subband[s];
  size_t at = subband->levelStart +
              (size_t)c * (size_t)subband->rows * subband->levelStride;
  if (s > 0 && job->scale[c][s])
    return read_high(job, c, s);
  for (int y = 0; y < subband->rows; ++y, at += subband->levelStride) {
    memset(job->levels + at, 0, (size_t)subband->cols * sizeof(*job->levels));
    memset(job->contexts + at, 0, (size_t)subband->cols);
  }
  return job->scale[c][s] ? read_low(job, c) : WV_OK;
}

// Every byte was read and every state is back where the writer began
static int is_finished(const wv_rans *rans) {
  for (int i = 0; i < rans->lanes; ++i)
    if (rans->state[i] != LEAST_STATE)
      return 0;
  return rans->wordsAt + (rans->rawBits + 7) / 8 == rans->size;
}

static int read_strip(wv_levels_job *job) {
  for (int i = 0; i < job->rans.lanes; ++i) {
    job->rans.state[i] = read_word(&job->rans);
    job->rans.state[i] |= read_word(&job->rans) << 16;
  }
  wv_clear_edges(job);
  for (int c = 0; c < job->tile->components; ++c)
    for (int s = 0; s < 1 + 3 * job->tile->depths; ++s)
      if (read_subband(job, c, s) != WV_OK || !is_inside(&job->rans))
        return WV_CORRUPT;
  return is_finished(&job->rans) ? WV_OK : WV_CORRUPT;
}

// The payloads of the strips come after four bytes for each one, with its size
// and, in the two highest bits, its lanes
int wv_levels_read(int32_t *levels, uint8_t *contexts, const wv_tile *tile,
                   const uint8_t *src, size_t size, void *work) {
  static const uint8_t lanes[4] = {1, 4, 16, WV_RANS_LANES};
  const int strips = (tile->paddedCols + WV_STRIP_COLS - 1) / WV_STRIP_COLS;
  uint8_t *base = wv_aligned(work);
  size_t at = 4 * (size_t)strips;
  if (size < at)
    return WV_CORRUPT;
  for (int i = 0; i < strips; ++i) {
    const uint8_t *p = src + 4 * i;
    wv_levels_job job = {.tile = tile,
                         .kernels = pick(),
                         .scale = tile->scale,
                         .levels = levels,
                         .contexts = contexts};
    job.rans.size = p[0] | (size_t)p[1] << 8 | (size_t)p[2] << 16 |
                    (size_t)(p[3] & 63) << 24;
    if (job.rans.size > size - at)
      return WV_CORRUPT;
    wv_set_levels_scratch(
        &job.scratch, base,
        wv_set_subbands(job.subband, tile, i * WV_STRIP_COLS));
    job.rans.lanes = lanes[p[3] >> 6];
    job.rans.src = src + at;
    job.rans.tables = get_tables(job.scratch.ownTables);
    if (read_strip(&job) != WV_OK)
      return WV_CORRUPT;
    at += job.rans.size;
  }
  return at == size ? WV_OK : WV_CORRUPT;
}
