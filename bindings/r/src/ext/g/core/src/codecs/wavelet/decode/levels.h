// What both sides of the levels share. levels.c reads them, encode/levels.c
// writes them, and the two run the functions of context.c, so they expect the
// same of every level.
//
// A strip of 128 columns goes component by component, each of them from the low
// band to the subbands of depth 0, and a subband row by row. In a row come
// first the even columns and then the odd ones. Nothing in half a row depends
// on the rest of that half, so a vector takes many columns at once. This is why
// the planes here keep the two halves of a row apart, the even one first.
//
// odd is 0 for the even half and 1 for the odd one, also as an index.

#ifndef GEOZL_WAVELET_DECODE_LEVELS_H
#define GEOZL_WAVELET_DECODE_LEVELS_H

#include "common/simd.h"

#include "tables.h"
#include "tile.h"

#define WV_RANS_LANES 32 // most rANS states of a strip, which take turns
#define WV_ROW_GAP 32    // values that a vector may touch beside a row
#define WV_MAX_HALF_ROW (WV_STRIP_COLS / 4) // of a subband of depth 0
#define WV_ROW_ROOM (WV_MAX_HALF_ROW + 3 * WV_ROW_GAP)
#define WV_SIGN_COMPONENTS 3 // components before that help with a sign
#define WV_SIGN_CLIP 16      // a sign sees levels up to this
#define WV_SIGN_WORTH                                                          \
  256                        // a subband whose levels are expected to add up to
                             // this may bring its own weights for the signs
#define WV_SIGN_FINE_BITS 3  // low bits of such a weight, which come raw
#define WV_CONTEXT_CLIP 1023 // a context sees magnitudes up to this
#define WV_SCALE_UNIT 34     // scale of a subband with a mean magnitude of 1

#define WV_MAX_LEVEL 32767    // magnitude of a level of a high subband
#define WV_MAX_LOW (1 << 28)  // of one of the low band, also as a difference
#define WV_MAX_LEVEL_ZEROS 24 // of the code for what symbol 15 leaves open

// Half a row goes in octets, eight levels side by side. An octet that is
// expected to add up to less than WV_FLAG_LIMIT, 0.3 of a level in 2^-14, has a
// flag that says whether all of them are 0.
#define WV_OCTET 8
#define WV_FLAG_LIMIT 4915

// The levels outside the low band have two quantizers, 0 with the even
// magnitudes and 1 with the odd ones and 0. The trellis chooses between them.
// It goes down every column with a state of 32, which begins at 0 and has the
// quantizer in its lowest bit.
#define WV_TRELLIS_ODD 18   // the bits that quantizer 1 turns over
#define WV_TRELLIS_PARITY 4 // the one that an odd (magnitude + 1) / 2 does

static inline uint8_t wv_next_state(int state, int magnitude) {
  const int half = (magnitude + 1) >> 1;
  return (uint8_t)(state >> 1 ^ (state & 1) * WV_TRELLIS_ODD ^
                   (half & 1) * WV_TRELLIS_PARITY);
}

// Rows of wvt_freq for the levels outside the low band. A row is the context,
// plus 64 for quantizer 1, plus 128 in an octet whose flag said that it has
// levels.
#define WV_BEHIND_FLAG 128
#define WV_HIGH_CONTEXTS 256

// How many low bits of a level come raw, by its context. The other bits are a
// symbol of the entropy coder.
#define WV_RAW_FROM_CONTEXT 41 // contexts under this one have none
static inline int wv_low_band_raw_bits(int context) { // in the low band
  return context < WV_RAW_FROM_CONTEXT ? 0 : (context - 37) >> 2;
}
static inline int wv_raw_bits(int context) { // in the other subbands
  return context < WV_RAW_FROM_CONTEXT ? 0
                                       : (context - WV_RAW_FROM_CONTEXT) >> 2;
}

// A symbol is found by the low 12 bits of a state, its slot. The slots are cut
// in so many buckets, and nearly all of them hold one or two symbols.
#define WV_BUCKETS 48
typedef struct {
  uint16_t split;                 // first slot of the second symbol
  uint16_t firstSize, secondSize; // the frequencies of the two, or 0 when the
                                  // bucket holds more and a search has to run
  uint16_t second;                // the second symbol, the first is one less
} wv_bucket;

// Tables that are built once and shared by all threads. The ones with 256 rows
// have a row for every mask of eight bits.
typedef struct {
  wv_bucket buckets[WV_HIGH_CONTEXTS * WV_BUCKETS];
  uint8_t pack[256][8];   // which bits are ones, in order
  uint8_t spread[256][8]; // how many ones are before a bit, 255 at a zero
  uint8_t words[256][16]; // spread for entries of two bytes
  uint8_t ones[256];      // how many there are
  uint8_t inverse[2][64], right[2][32]; // the low and the high bytes of
                                        // wvt_inverse and wvt_right
} wv_level_tables;

// The payload of a strip while it is read
typedef struct {
  uint32_t state[WV_RANS_LANES];
  int lanes; // states in use, 1, 4, 16 or 32
  const uint8_t *src;
  size_t size;
  size_t wordsAt; // byte of the next word, goes past size in a damaged tile
  size_t rawBits; // bits already taken from the end
  const wv_level_tables *tables;
} wv_rans;

// The part of a subband that is in a strip, the same for every component. A row
// in a plane has first its even columns and then the odd ones.
typedef struct {
  int rows, cols;     // cols may be odd at the largest depths
  size_t halfStride;  // values from half a row to the next one in a plane
  size_t planeStart;  // its first value in a plane
  size_t levelStart;  // its first level of component 0, in the whole tile
  size_t levelStride; // levels from a row to the next one there
} wv_subband;

// The weights of a context, whose sum is an expected magnitude in 2^-14.
// Those of a subband that is not there are 0. context_weights.h says what each
// one is for.
typedef struct {
  uint32_t bias;
  uint32_t parent[3];             // the subband one depth further
  uint32_t before[4], before2[2]; // this subband one and two components before
  uint32_t sibling[3], sibling2[3]; // one and two subbands before in this depth
  uint32_t gain[2];   // [odd] what that half keeps of all those, in 2^-10
  uint32_t offset[2]; // [odd] added after the gain
  uint32_t own[2][5]; // [odd] this subband
  int small;          // 1 when all are under 2^15, as the vectors need
} wv_context_weights;

// The rows of magnitudes that a row looks at, or zeros where there are none.
// The first three pointers follow the columns of half a row. The others are at
// the first even column of a row, and the odd columns are halfStride further.
typedef struct {
  const uint32_t *parentSum;    // bias and parent, but for the last weight
  const uint16_t *parentNear;   // the closest row beside that of the parent
  const uint16_t *parentBeside; // the row of the parent from column -1 on
  const uint16_t *before[3], *before2[3], *sibling[3],
      *sibling2[3];                      // rows y, y - 1 and y + 1
  const uint16_t *self, *above, *above2; // rows y, y - 1 and y - 2
  ptrdiff_t halfStride;
} wv_neighbours;

// The work memory of a strip. Planes have all the subbands of a component, the
// rest is for half a row.
typedef struct {
  // Planes of magnitudes up to WV_CONTEXT_CLIP. Component c is in c % 3.
  uint16_t *clipped[3];
  // Planes of levels up to WV_SIGN_CLIP. Component c is in c % 4.
  int8_t *signLevels[WV_SIGN_COMPONENTS + 1];
  uint16_t *magnitude[2];  // [odd]
  uint16_t *parentRows[3]; // rows y / 2 - 1, y / 2 and y / 2 + 1 of the parent,
                           // with their halves together
  uint32_t *parentSum;     // see wv_neighbours
  uint32_t *octetSums;     // expected magnitude of every octet, 2^-14
  uint8_t *states[2];      // [odd] of the trellis
  uint8_t *contexts[2];    // [odd] with the quantizer in bit 6
  uint8_t *symbols;
  uint8_t *lowContexts;       // of the low band, which has no states
  uint8_t *packed;            // answers of the flags, then the contexts and
                              // symbols of the octets with levels
  uint8_t *coded;             // of every octet, see read_flags in levels.c
  uint8_t *guesses;           // 255 for every sign that should be a minus
  uint8_t *nonZero;           // a bit for every level that has a sign
  uint16_t *chance;           // frequencies of the choices, of 4096
  wv_level_tables *ownTables; // used until the shared ones are there
} wv_levels_scratch;

// What the signs of half a row are guessed from, a sum of levels around with
// weights. The inputs go in pairs, first those with weights over 0 and then the
// others. An odd one repeats with a weight of 0.
typedef struct {
  const int8_t *row[WVT_SIGN_TAPS + 1]; // from the first column on
  int8_t weight[WVT_SIGN_TAPS + 1];
  const int8_t *firstRow[WVT_SIGN_TAPS + 1]; // the same for row 0
  int8_t rowsUp[WVT_SIGN_TAPS + 1]; // how far above it is, -1 for below
  int count, positive;              // all of them, and those over 0
} wv_sign_inputs;

// The work on half a row of n columns, one set for each instruction set. The
// arrays have room for WV_ROW_GAP values more, which may change.
typedef struct {
  // The context of every level, with its quantizer in bit 6, and what is
  // expected of every octet
  void (*contexts)(uint8_t *context, uint32_t *sums, const uint8_t *state,
                   const wv_context_weights *weights,
                   const wv_neighbours *around, int odd, int n);
  // n symbols of the entropy coder, context has their rows of wvt_freq
  void (*symbols)(wv_rans *rans, const uint8_t *context, uint8_t *symbol,
                  int n);
  // n choices between 0 and 255. chance is the frequency of 0, of 4096.
  void (*binary)(wv_rans *rans, const uint16_t *chance, uint8_t *symbol, int n);
  // Symbols and raw bits to magnitudes. clipped is the same up to
  // WV_CONTEXT_CLIP, state goes on to the next row and *peak grows to the
  // largest magnitude.
  void (*magnitudes)(wv_rans *rans, uint16_t *magnitude, uint16_t *clipped,
                     uint8_t *state, int *peak, const uint8_t *symbol,
                     const uint8_t *context, int n);
  // Guesses the sign of every level that is not 0, flip is 255 for a minus and
  // chance how sure that is. mask gets a bit for each of those levels. Returns
  // how many there are.
  int (*guess_signs)(uint16_t *chance, uint8_t *flip, uint8_t *mask,
                     const uint16_t *magnitude, const uint8_t *context,
                     const wv_sign_inputs *inputs, int n,
                     const wv_level_tables *tables);
  // Gives the magnitudes of half a row their signs, 255 in symbol says that the
  // guess was wrong. signLevels gets them up to WV_SIGN_CLIP. The vectors write
  // to levels, a whole row of cols, when they do the odd half, so both halves
  // have to run, the even one first.
  void (*apply_signs)(int32_t *levels, uint16_t *const magnitude[2],
                      int8_t *signLevels, const uint8_t *symbol,
                      const uint8_t *flip, const uint8_t *mask, int odd,
                      int cols, const wv_level_tables *tables);
} wv_level_kernels;

// A strip of a tile. In the functions below c is a component and s a subband, 0
// for the low band and then HL, LH and HH from the largest depth to depth 0.
typedef struct {
  const wv_tile *tile;
  const wv_level_kernels *kernels;
  wv_rans rans;
  wv_levels_scratch scratch;
  wv_subband subband[WV_MAX_SUBBANDS];
  const uint8_t (*scale)[WV_MAX_SUBBANDS]; // [component], as in the tile
  int32_t *levels;                         // of the whole tile
  uint8_t *contexts;
} wv_levels_job;

// From the first even column of a row to the first one of a half, and to the
// one at its left. The one at its right is one further than that. Even column i
// stands between the odd ones i - 1 and i, and odd column i between the even
// ones i and i + 1.
static inline ptrdiff_t wv_same_column(const wv_neighbours *around, int odd) {
  return odd ? around->halfStride : 0;
}

static inline ptrdiff_t wv_left_column(const wv_neighbours *around, int odd) {
  return odd ? 0 : around->halfStride - 1;
}

// The context of a level that is expected to be size, in 2^-14. There are four
// for every octave.
static inline int wv_context_of(uint32_t size) {
  int octave, context;
  if (size < 32)
    return 0;
  octave = wv_high_bit(size);
  context = 4 * (octave - 5) + (int)((size >> (octave - 2)) & 3);
  return context < 63 ? context : 63;
}

// Columns in one half of a row
static inline int wv_half_cols(const wv_subband *subband, int odd) {
  return (subband->cols + !odd) / 2;
}

// How sure a guess is, a row of wvt_right. That grows with the sum and with the
// level, and falls with the size that the context expects. It stays in 16 bits,
// and what goes over is cut in the same way in every path.
static inline uint32_t wv_sign_strength(int sum, uint32_t level, int context) {
  const uint32_t v = wv_min_u32(4 * (uint32_t)(sum < 0 ? -sum : sum), 65535);
  const uint32_t x = (wv_min_u32(level, 64) << 9) * wvt_inverse[context] >> 16;
  return wv_min_u32(v * x >> 16, 31);
}

// The subbands that a context looks at, the first value of each one in its
// plane, or NULL when it has no levels
typedef struct {
  const uint16_t *self, *parent, *before, *before2, *sibling, *sibling2;
} wv_context_planes;

// The same for the signs. before has the components one, two and three before.
typedef struct {
  const int8_t *before[WV_SIGN_COMPONENTS];
  int8_t *self;
  int8_t weight[WVT_SIGN_TAPS];
} wv_sign_planes;

// The level that weight i of wvt_sign multiplies, for the first column of half
// of row 0, or NULL when there is none. Each component before gives the one at
// the same point and those at the left, at the right, above and below. The
// subband itself gives the one above, those at the left and at the right of
// that, the one two rows above, and for the odd half its two neighbours in the
// row. rowsUp gets the rows that have to be above, or -1 for one below.
static inline const int8_t *wv_sign_input(const wv_sign_planes *planes,
                                          const wv_subband *subband, int odd,
                                          int i, int8_t *rowsUp) {
  static const int8_t ownRowsUp[WVT_SIGN_TAPS - 5 * WV_SIGN_COMPONENTS] = {
      1, 1, 1, 2, 0, 0};
  const ptrdiff_t half = (ptrdiff_t)subband->halfStride, row = 2 * half;
  const ptrdiff_t same = odd ? half : 0, left = odd ? 0 : half - 1;
  if (i < 5 * WV_SIGN_COMPONENTS) {
    const int8_t *before = planes->before[i / 5];
    const ptrdiff_t at[5] = {same, left, left + 1, same - row, same + row};
    *rowsUp = (int8_t)(i % 5 == 3 ? 1 : i % 5 == 4 ? -1 : 0);
    return before ? before + at[i % 5] : NULL;
  }
  i -= 5 * WV_SIGN_COMPONENTS;
  *rowsUp = ownRowsUp[i];
  if (i >= 4)
    return odd ? planes->self + (i - 4) : NULL;
  return planes->self - *rowsUp * row +
         (i == 1   ? left
          : i == 2 ? left + 1
                   : same);
}

// Whether the component that input i looks at has levels
static inline int wv_has_sign_input(const wv_sign_planes *planes, int i) {
  return i >= 5 * WV_SIGN_COMPONENTS || planes->before[i / 5] != NULL;
}

// Room for half a row of the finest subband with a gap at both sides
static inline void *wv_arena_row(wv_arena *arena, size_t bytes) {
  uint8_t *p = wv_arena_take(arena, WV_ROW_ROOM * bytes);
  return p ? p + WV_ROW_GAP * bytes : NULL;
}

// context.c. A row that is not there, look at it from WV_ROW_GAP on.
extern const uint16_t wv_zeros[2 * WV_ROW_ROOM];

// Everything in the tables but the buckets
void wv_build_mask_tables(wv_level_tables *tables);
// levels.c
void wv_build_buckets(wv_bucket buckets[WV_HIGH_CONTEXTS * WV_BUCKETS]);

// Both sides call the next ones in this order, wv_set_subbands and
// wv_set_levels_scratch for a strip, the weights and the planes for a subband,
// the parent for every second row and the neighbours for each row.

// Sets the subbands of the strip that begins at column x of the tile. Returns
// the values of a plane.
size_t wv_set_subbands(wv_subband *subband, const wv_tile *tile, int x);
// Cuts the work memory. With base NULL it only returns the bytes.
size_t wv_set_levels_scratch(wv_levels_scratch *scratch, uint8_t *base,
                             size_t plane);
// Zeros in the gap before the first row of every subband
void wv_clear_edges(wv_levels_job *job);

// The weights of the contexts of subband s of component c, from the scales of
// the tile
void wv_set_context_weights(wv_context_weights *weights,
                            const uint8_t (*scale)[WV_MAX_SUBBANDS], int depths,
                            int c, int s);
wv_context_planes wv_find_context_planes(const wv_levels_job *job, int c,
                                         int s);
// Moves the rows of the parent one further, for an even row y
void wv_next_parent(wv_levels_job *job, const wv_context_weights *weights,
                    const wv_context_planes *planes, int s, int y);
void wv_set_neighbours(wv_neighbours *around, const wv_levels_job *job,
                       const wv_context_planes *planes, int s, int y);
// The plain C of the contexts in wv_level_kernels, which holds for any weights
void wv_contexts_plain(uint8_t *context, uint32_t *sums, const uint8_t *state,
                       const wv_context_weights *w, const wv_neighbours *r,
                       int odd, int n);
// Puts the even and the odd columns back in one row of n
void wv_join_bytes(uint8_t *to, const uint8_t *even, const uint8_t *odd, int n);

// Whether a subband has room for its own weights for the signs. Both sides know
// it from the scale and the size.
int wv_may_have_sign_weights(const wv_levels_job *job, int c, int s);
void wv_find_sign_planes(wv_sign_planes *planes, const wv_levels_job *job,
                         int c, int s);
// The inputs of half a row, and then their rows for row y
void wv_set_sign_inputs(wv_sign_inputs *inputs, const wv_sign_planes *planes,
                        const wv_subband *subband, int odd);
void wv_set_sign_rows(wv_sign_inputs *inputs, const wv_subband *subband, int y);

// The best kernels for this machine
const wv_level_kernels *wv_pick_level_kernels(void);

#endif // GEOZL_WAVELET_DECODE_LEVELS_H
