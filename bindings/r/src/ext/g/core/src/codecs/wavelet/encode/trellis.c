// Chooses the size of every level of the high subbands. A level far from its
// coefficient costs error and a large one costs bits, so the search looks for
// the least squared error plus WVE_BIT_PRICE times the bits. trial.c calls
// wve_trellis for every sweep, and levels.c writes what the last one leaves.
//
// A level cannot be chosen alone, because it changes two things for the levels
// that the reader reads after it.
//
// The first is their quantizer. There are two, both in steps of two. One has
// the even levels, the other one has 0 and the odd levels. Going down a column
// the reader keeps a state of 5 bits. Its lowest bit says which quantizer the
// next level uses, and every level moves the state (WV_TRELLIS_ODD). Together
// they have all the levels, so a good path through the states falls closer to
// the coefficients than one quantizer with the same bits.
//
// The second is their price. The reader expects a size for every level, its
// context, from the levels around it that it already has. After a large level
// another large one takes fewer bits and a 0 takes more.
//
// So the search takes a whole column. It goes down the rows and keeps the
// cheapest path of levels to each of the 32 states. Two paths that meet in a
// state have the same quantizers ahead, so only the cheaper one goes on. A
// context sees the last two levels of the column. Every path remembers the last
// one, and of the other one only if it was 0, else the rounded coefficient
// stands for it. A row tries the candidates of its coefficient, which are the
// two levels under it, the two over it and 0. After the last row the cheapest
// state wins and the way back up gives its levels.
//
// Meanwhile the other columns keep their levels. A sweep goes once over all the
// columns from left to right, so those before have new levels and those after
// still have the ones of the last sweep. What a column does to the bits of the
// levels after it counts too, they are called later levels here. Another sweep
// sees better levels around and finds better ones.
//
// The reader goes row by row and in strips of 128 columns that do not see each
// other, so the contexts of a sweep are only close to its own. levels.c finds
// the right ones when it writes the levels.
//
// The file begins with the memory. Then come the tables of prices, the expected
// sizes, the levels on their way in and out, the bits of later levels, the walk
// down the rows, a column, a subband and the sweep. wve_trellis at the end is
// the best place to begin.
//
// The search works in integers, so every vector path finds the same levels. Its
// planes have the rows of a column side by side, because it runs along them.

#include "codecs/wavelet/decode/context_weights.h"
#include "codecs/wavelet/decode/levels.h"
#include "encoder.h"

#include <math.h>
#include <string.h>

// From the format. A quantizer has 64 contexts, and 31 zeros in a row bring
// every state back to itself.
#define STATES 32
#define CONTEXTS 64
#define ZERO_PERIOD 31

// Memory. A context sees two components before its own, so with the one that
// comes next there are four at work. It sees two columns to each side.
#define COMPONENTS_KEPT 4
#define EDGE 2   // columns and rows of zeros around a subband
#define PAD 64   // rows that a vector may go past a column
#define STRIP 16 // columns that are turned at a time

// A magnitude is in 1/64 of a level. Its whole part has a set of candidates up
// to 63, and larger ones take the set of 60 to 63 with the same parity.
#define FRACTION 64
#define WHOLES 64
#define LARGEST 32764.f // two levels more still have 15 bits
#define HALVES 32       // rows of prices, by half a level rounded up

// Contexts that a vector looks up at a time. A row of prices goes on after the
// last context, so a lookup from any of them stays inside.
#define LOOKUP 32
#define PRICE_ROW (CONTEXTS + LOOKUP)

// Costs. The price of a row has to fit in a byte, so they are small numbers. In
// a double some prices would round the other way and give other tiles.
#define SQUARE_COST 32 // of an error of one level
#define BIT_COST (SQUARE_COST * (float)WVE_BIT_PRICE)
#define NEVER 8192 // of a candidate that is not there, over any other cost
// The reader begins in state 0. The other states begin with this cost, and no
// path from them can win, because one from state 0 gets to any state in 62
// searched rows or less and each of them costs at most 255.
#define FAR 30000

// Choices of the search. Other values give other levels, also right.
#define EMPTY_LOSS 3.0   // squares a level has to lose for a row to stay empty
#define LATER_SHARE 0.75 // of the bits of later levels, which may still change
#define LATER_BELOW 24   // contexts of a lookup under the one of its level

// The costs of a square, which is 512 for an error of one level, and of 1/16 of
// a later bit, as factors of round_15
#define SQUARE_FACTOR (SQUARE_COST * 64)
#define LATER_FACTOR ((int)(BIT_COST * LATER_SHARE * 2048 + .5))

#define TAIL 2 // rows under a level that have it in their contexts
#define JUMP 3 // empty rows after them that are worth a jump

// Six columns of the same subband, three subbands of the same size and four
// levels of a finer one
#define MAX_LATER 13

// A subband in the planes. The zeros around it save a look for the border.
typedef struct {
  int rows, cols;
  size_t levelStart;   // its first level of component 0 in the packed order
  size_t planeStart;   // its first level in a plane
  ptrdiff_t colStride; // from a column to the next one
} subband_shape;

// The planes of a component
typedef struct {
  uint16_t *level;    // up to WV_CONTEXT_CLIP
  uint32_t *expected; // the size that the reader expects, 14 fractional bits
  // where the level is in laterBits, its row and the first context there
  uint8_t *laterRow, *laterContext;
} component_levels;

// The candidates of a magnitude depend on its whole part. Candidate i of 0 to 3
// is the level from whole - 1 to whole + 2 with (level + 1) % 4 == i, so i says
// its quantizer, ~i & 1, and if half of it is odd, i >> 1. For a whole of 5
// they are the levels 7, 4, 5 and 6. The code of a candidate is 4 + i and the
// one of a zero is 0. Arrays of 8 have the zero after the four candidates.
typedef struct {
  int16_t wholeMinusLevel[8]; // 1/64
  int16_t floor[8];           // price of the level in its cheapest context
  uint8_t laterAt[16];        // the two bytes of its later bits
  uint8_t offsetAt[8];        // where it is in a row of offsets
  int16_t levelMinusWhole[4];
  uint16_t priceStart[4]; // its row in contextPrice
} candidate_set;

// What the search looks up. It is the same for every tile.
typedef struct {
  // bits of a symbol by quantizer and context, 1/256
  uint16_t symbolBits[2][CONTEXTS][16];
  // price of half a level by quantizer and context, over its floor
  uint8_t contextPrice[2 * HALVES * PRICE_ROW];
  // bits of a later level by context, 1/16. A row for each quantizer of 0, of 1
  // to 2, of 3 to 4 and of more.
  uint8_t laterBits[8 * LOOKUP];
  uint8_t laterRow[WV_CONTEXT_CLIP + 1], laterContext[WV_CONTEXT_CLIP + 1];
  candidate_set candidates[WHOLES + 1];     // the last one only has the zero
  uint8_t stateBefore[ZERO_PERIOD][STATES]; // a run of zeros, by its length
  uint8_t zeroQuantizers[STATES][3 * ZERO_PERIOD]; // of a run from a state
} price_tables;

// The column at work, an entry for every row
typedef struct {
  uint32_t weightAbove[2];   // of the levels one and two rows up
  const uint32_t *magnitude; // of the coefficients, 1/64 of a level
  uint16_t *level;           // of the last sweep, in the plane
  uint32_t *expected;        // the same
  uint32_t *expectedAlone;   // without the two levels above
  uint16_t *whole;           // part of the magnitude
  uint8_t *fraction;         // and the rest of it
  uint16_t *lowest;          // the first of the four levels of laterBits
  uint16_t *nominal;         // the nearest level but 0, for one two rows up
  uint8_t *context;          // of expected
  uint8_t *contextAlone;     // of expectedAlone
  uint8_t *mayHaveLevel;     // 0 where only a zero is worth it
  uint16_t (*laterBits)[4];  // of the later levels, for four levels here
  uint8_t (*choice)[STATES]; // the code that leads to every state
  uint8_t *code;             // of the best path
  int32_t *change;           // of the levels against the last sweep
} column;

// Later levels with the column in their contexts, one for every row
typedef struct {
  const uint32_t *expected;
  const uint8_t *laterRow, *laterContext;
  uint32_t weight; // of the column in expected
  int rowStep;     // 2 in a subband with twice the rows
} later_column;

// A subband with this one in its contexts
typedef struct {
  const component_levels *levels;
  const subband_shape *shape;
  uint32_t weight[2]; // for its even and odd columns
} later_subband;

// The cheapest path to every state. A history is the code of its last level,
// and 8 more when the level before was not 0.
typedef struct {
  uint16_t cost[STATES];
  uint8_t history[STATES];
} state_paths;

// Rows that are searched, the others only have zeros
typedef struct {
  int from, to;
} row_run;

// The work that has vectors, for the rows from "from" to "to"
typedef struct {
  // Sets laterBits. May write up to PAD - 1 rows more.
  void (*sum_later_bits)(const column *col, const later_column *later,
                         int count, const uint8_t *laterBits, int from, int to);
  void (*search_rows)(state_paths *paths, const column *col,
                      const price_tables *tables, const int8_t (*offsets)[8],
                      int from, int to);
} trellis_kernels;

// A sweep over the tile
typedef struct {
  const wv_tile *tile;
  const float *magnitudes; // the arguments of wve_trellis
  uint16_t *levels;
  uint8_t *quantizers;
  const trellis_kernels *kernels;
  subband_shape shape[WV_MAX_SUBBANDS];
  uint8_t scale[WV_MAX_BANDS][WV_MAX_SUBBANDS]; // 0 without levels
  component_levels kept[COMPONENTS_KEPT];
  size_t planeSize;
  price_tables *tables;
  column column;
  row_run *runs;
  uint32_t *others, *parentSum; // the expected sizes of a column in the making
  uint32_t *stripMagnitude;     // STRIP columns, turned
  uint16_t *stripLevel;
  uint8_t *stripQuantizer;
} trellis_sweep;

// A subband of a component, what all its columns share
typedef struct {
  int component, subband;
  const subband_shape *shape;
  component_levels *levels;
  wv_context_weights weights;
  later_subband later[4];
  int laterCount;
  int8_t offsets[CONTEXTS][8]; // what the reader adds to a level, 1/64
  uint8_t smallest[CONTEXTS];  // magnitude that may have a level, 1/64
} subband_search;

static inline const candidate_set *candidates_of(const price_tables *tables,
                                                 int whole) {
  return &tables->candidates[whole < WHOLES ? whole : WHOLES - 4 + (whole & 3)];
}

static component_levels *levels_of(trellis_sweep *sweep, int c) {
  return &sweep->kept[c % COMPONENTS_KEPT];
}

// Whether there is such a component and high subband with levels
static int has_levels(const trellis_sweep *sweep, int c, int s) {
  return c >= 0 && s > 0 && sweep->scale[c][s] > 0;
}

// memory

static void set_shapes(trellis_sweep *sweep) {
  const wv_tile *tile = sweep->tile;
  size_t levelStart = 0, planeStart = PAD;
  for (int s = 1; s <= 3 * tile->depths; ++s) {
    subband_shape *shape = &sweep->shape[s];
    const int down = tile->depths + 1 - (s + 2) / 3;
    shape->rows = tile->paddedRows >> down;
    shape->cols = tile->paddedCols >> down;
    shape->colStride = (ptrdiff_t)WV_ROUND_UP((size_t)shape->rows + EDGE);
    shape->levelStart = levelStart;
    shape->planeStart = planeStart + EDGE * (size_t)shape->colStride;
    levelStart +=
        (size_t)tile->components * (size_t)shape->rows * (size_t)shape->cols;
    planeStart += ((size_t)shape->cols + 2 * EDGE) * (size_t)shape->colStride;
  }
  sweep->planeSize = planeStart + 2 * PAD;
}

// An array for a column with room for PAD entries before the first one
static void *take_column(wv_arena *arena, size_t rows, size_t bytes) {
  uint8_t *p = wv_arena_take(arena, (rows + 2 * PAD) * bytes);
  return p ? p + PAD * bytes : NULL;
}

static size_t set_memory(trellis_sweep *sweep, uint8_t *base) {
  wv_arena arena = {base, 0};
  column *col = &sweep->column;
  size_t rows;
  set_shapes(sweep);
  rows = (size_t)sweep->shape[3 * sweep->tile->depths].colStride;
  for (int i = 0; i < wv_min(COMPONENTS_KEPT, sweep->tile->components); ++i) {
    component_levels *levels = &sweep->kept[i];
    levels->level = wv_arena_take(&arena, sweep->planeSize * 2);
    levels->expected = wv_arena_take(&arena, sweep->planeSize * 4);
    levels->laterContext = wv_arena_take(&arena, sweep->planeSize);
    levels->laterRow = wv_arena_take(&arena, sweep->planeSize);
  }
  sweep->tables = wv_arena_take(&arena, sizeof(*sweep->tables));
  sweep->runs = wv_arena_take(&arena, rows * sizeof(*sweep->runs));
  sweep->others = wv_arena_take(&arena, rows * 4);
  sweep->parentSum = wv_arena_take(&arena, rows * 4);
  sweep->stripMagnitude = wv_arena_take(&arena, STRIP * rows * 4);
  sweep->stripLevel = wv_arena_take(&arena, STRIP * rows * 2);
  sweep->stripQuantizer = wv_arena_take(&arena, STRIP * rows);
  col->expectedAlone = take_column(&arena, rows, 4);
  col->whole = take_column(&arena, rows, 2);
  col->fraction = take_column(&arena, rows, 1);
  col->lowest = take_column(&arena, rows, 2);
  col->nominal = take_column(&arena, rows, 2);
  col->context = take_column(&arena, rows, 1);
  col->contextAlone = take_column(&arena, rows, 1);
  col->mayHaveLevel = take_column(&arena, rows, 1);
  col->laterBits = take_column(&arena, rows, sizeof(*col->laterBits));
  col->choice = wv_arena_take(&arena, rows * sizeof(*col->choice));
  col->code = take_column(&arena, rows, 1);
  col->change = take_column(&arena, rows, 4);
  return arena.used;
}

// Empties the planes. What stays of that around the subbands stands for levels
// that are not there, and a first context of 255 makes their bits the same
// whatever the column does. The two rows over a column are empty too.
static void clear_planes(trellis_sweep *sweep) {
  column *col = &sweep->column;
  const size_t rows = (size_t)sweep->shape[3 * sweep->tile->depths].colStride;
  for (int i = 0; i < wv_min(COMPONENTS_KEPT, sweep->tile->components); ++i) {
    memset(sweep->kept[i].level, 0, sweep->planeSize * 2);
    memset(sweep->kept[i].expected, 0, sweep->planeSize * 4);
    memset(sweep->kept[i].laterContext, 255, sweep->planeSize);
    memset(sweep->kept[i].laterRow, 0, sweep->planeSize);
  }
  memset(col->laterBits, 0, rows * sizeof(*col->laterBits));
  memset(col->whole - 2, 0, 2 * sizeof(*col->whole));
  memset(col->nominal - 2, 0, 2 * sizeof(*col->nominal));
}

// contexts

// wv_context_of() from the exponent and two bits of the mantissa of a float, so
// that a loop over it can use vectors. 528 is four times the exponent of 32.
static inline int context_of(uint32_t expected) {
  const float f = (float)(int32_t)expected;
  int32_t bits;
  memcpy(&bits, &f, sizeof(bits));
  return wv_clamp((bits >> 21) - 528, 0, CONTEXTS - 1);
}

static void to_contexts(uint8_t *restrict to, const uint32_t *restrict expected,
                        int rows) {
  for (int y = 0; y < rows; ++y)
    to[y] = (uint8_t)context_of(expected[y]);
}

// prices

// Bits of half a level in 1/256, which are its symbol, the raw bits, the sign
// and what follows the open symbol 15
static int bits_of_half(const uint16_t symbolBits[16], int context, int half) {
  const int raw = wv_raw_bits(context), symbol = half >> raw;
  int bits = 256 * (raw + (half > 0)) + symbolBits[wv_min(symbol, 15)];
  if (symbol >= 15)
    bits += 256 * (2 * wv_high_bit((unsigned)symbol - 14) + 1);
  return bits;
}

static uint8_t to_byte(double v) {
  return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : nearbyint(v));
}

// Splits the price of half a level in its floor, over all the contexts of both
// quantizers, and what a context adds to it
static void set_context_prices(price_tables *tables, int16_t floors[HALVES]) {
  for (int half = 0; half < HALVES; ++half) {
    int bits[2][CONTEXTS], least = INT32_MAX;
    for (int q = 0; q < 2; ++q)
      for (int k = 0; k < CONTEXTS; ++k) {
        bits[q][k] = bits_of_half(tables->symbolBits[q][k], k, half);
        least = wv_min(least, bits[q][k]);
      }
    floors[half] = (int16_t)nearbyint(least * (double)BIT_COST / 256);
    for (int q = 0; q < 2; ++q)
      for (int k = 0; k < PRICE_ROW; ++k)
        tables->contextPrice[(q * HALVES + half) * PRICE_ROW + k] =
            to_byte((bits[q][wv_min(k, CONTEXTS - 1)] - least) *
                    (double)BIT_COST / 256);
  }
}

// What a context costs a later level over 4. It depends on how far the context
// is from the one that expects the level, so one row does for all of them. This
// is the average of the levels 6 to 46. Position LATER_BELOW is for their own
// context.
static void average_large_levels(double cost[LOOKUP],
                                 const uint16_t (*symbolBits)[16]) {
  double least = 1e9;
  for (int i = 0; i < LOOKUP; ++i) {
    int count = 0;
    cost[i] = 0;
    for (int half = 3; half < 24; ++half) {
      const int own = context_of((uint32_t)half << 15);
      const int k = own + i - LATER_BELOW;
      if (k < 0 || k > CONTEXTS - 2)
        continue;
      cost[i] += bits_of_half(symbolBits[k], k, half) -
                 bits_of_half(symbolBits[own], own, half);
      ++count;
    }
    cost[i] /= count;
    least = cost[i] < least ? cost[i] : least;
  }
  for (int i = 0; i < LOOKUP; ++i)
    cost[i] -= least;
}

// The bits of later levels, and where a level finds its row
static void set_later_bits(price_tables *tables) {
  static const uint8_t first[3] = {12, 12, 24}; // context of the small levels
  for (int q = 0; q < 2; ++q) {
    double large[LOOKUP];
    average_large_levels(large, tables->symbolBits[q]);
    for (int i = 0; i < LOOKUP; ++i) {
      for (int half = 0; half < 3; ++half) {
        const int k = first[half] + i;
        tables->laterBits[(2 * half + q) * LOOKUP + i] =
            to_byte(bits_of_half(tables->symbolBits[q][k], k, half) / 16.);
      }
      tables->laterBits[(6 + q) * LOOKUP + i] = to_byte(large[i] / 16);
    }
  }
  for (int level = 0; level <= WV_CONTEXT_CLIP; ++level) {
    const int half = (level + 1) >> 1;
    tables->laterRow[level] = (uint8_t)(wv_min(half, 3) * 2 * LOOKUP);
    tables->laterContext[level] =
        half < 3 ? first[half]
                 : (uint8_t)(context_of((uint32_t)half << 15) - LATER_BELOW);
  }
}

static void set_candidates(price_tables *tables, const int16_t floors[HALVES]) {
  for (int whole = 0; whole <= WHOLES; ++whole) {
    candidate_set *set = &tables->candidates[whole];
    const int lowest = wv_max(whole - 1, 0);
    memset(set, 0, sizeof(*set));
    for (int i = 0; i < 8; ++i)
      set->floor[i] = NEVER;
    for (int i = 0; i < 4 && whole < WHOLES; ++i) {
      const int level = whole - 1 + ((i - whole) & 3);
      const int half = wv_min((level + 1) >> 1, HALVES - 1);
      set->levelMinusWhole[i] = (int16_t)(wv_max(level, 0) - whole);
      set->priceStart[i] = (uint16_t)(((~i & 1) * HALVES + half) * PRICE_ROW);
      if (level <= 0)
        continue;
      set->wholeMinusLevel[i] = (int16_t)(FRACTION * (whole - level));
      set->floor[i] = floors[half];
      set->offsetAt[i] = (uint8_t)(level < 5 ? level : 5 + (~level & 1));
      set->laterAt[2 * i] = (uint8_t)(2 * (level - lowest));
    }
    if (whole < 3 || whole == WHOLES) { // a zero is too far from the others
      set->wholeMinusLevel[4] = (int16_t)(whole < 3 ? FRACTION * whole : 0);
      set->floor[4] = floors[0];
    }
    for (int i = 0; i < 8; ++i)
      set->laterAt[2 * i + 1] = set->laterAt[2 * i] + 1;
  }
}

static void set_zero_runs(price_tables *tables) {
  for (int first = 0; first < STATES; ++first) {
    int state = first;
    for (int i = 0; i < 3 * ZERO_PERIOD; ++i) {
      if (i < ZERO_PERIOD)
        tables->stateBefore[i][state] = (uint8_t)first;
      tables->zeroQuantizers[first][i] = state & 1;
      state = wv_next_state(state, 0);
    }
  }
}

static void set_tables(price_tables *tables) {
  int16_t floors[HALVES];
  for (int k = 0; k < 2 * CONTEXTS; ++k)
    for (int i = 0; i < 16; ++i) // a frequency of f in 4096 takes 12 - log2(f)
      tables->symbolBits[k / CONTEXTS][k % CONTEXTS][i] =
          (uint16_t)nearbyint(256 * (12 - log2(wvt_freq[k][i])));
  set_context_prices(tables, floors);
  set_later_bits(tables);
  set_candidates(tables, floors);
  set_zero_runs(tables);
}

// expected sizes

// The weights of the reader, with the scales as they are now
static wv_context_weights get_weights(const trellis_sweep *sweep, int c,
                                      int s) {
  wv_context_weights weights;
  wv_set_context_weights(&weights,
                         (const uint8_t(*)[WV_MAX_SUBBANDS])sweep->scale,
                         sweep->tile->depths, c, s);
  return weights;
}

// The nine levels around the same position of another subband. The weights are
// for that position, the columns beside, the rows beside and the corners.
static void add_around(uint32_t *restrict sum, const uint16_t *restrict col,
                       ptrdiff_t colStride, const uint32_t *restrict weight,
                       int rows) {
  const uint16_t *left = col - colStride, *right = col + colStride;
  for (int y = 0; y < rows; ++y)
    sum[y] += weight[0] * col[y] + weight[1] * ((uint32_t)left[y] + right[y]) +
              weight[2] * ((uint32_t)col[y - 1] + col[y + 1]) +
              weight[3] * ((uint32_t)left[y - 1] + right[y - 1] + left[y + 1] +
                           right[y + 1]);
}

// The parent has half the rows. nearest is from its column to the one that is
// closest to this one.
static void add_parent(uint32_t *restrict sum, uint32_t *restrict shared,
                       const uint16_t *restrict col, ptrdiff_t colStride,
                       ptrdiff_t nearest, const uint32_t *restrict weight,
                       int rows) {
  const uint16_t *left = col - colStride, *right = col + colStride;
  for (int y = 0; y < rows; ++y)
    shared[y] =
        weight[0] * col[y] +
        weight[1] * ((uint32_t)left[y] + right[y] + col[y - 1] + col[y + 1]) +
        weight[2] * col[y + nearest];
  for (int y = 0; y < rows; ++y) {
    sum[2 * y] += shared[y] + weight[2] * col[y - 1];
    sum[2 * y + 1] += shared[y] + weight[2] * col[y + 1];
  }
}

// The levels before in the same subband
static void add_own(uint32_t *restrict expected,
                    const uint32_t *restrict others,
                    const uint16_t *restrict col, ptrdiff_t colStride,
                    uint32_t offset, uint32_t gain,
                    const uint32_t *restrict weight, int rows) {
  const uint16_t *left = col - colStride, *right = col + colStride;
  const uint16_t *left2 = left - colStride, *right2 = right + colStride;
  for (int y = 0; y < rows; ++y) {
    const uint32_t v = others[y] < (1u << 22) - 1 ? others[y] : (1u << 22) - 1;
    expected[y] = offset + (v * gain >> 10) + weight[0] * col[y - 1] +
                  weight[1] * ((uint32_t)left[y - 1] + right[y - 1]) +
                  weight[2] * col[y - 2] +
                  weight[3] * ((uint32_t)left2[y - 1] + right2[y - 1]) +
                  weight[4] * ((uint32_t)left[y] + right[y]);
  }
}

// The levels around column x in the other subbands
static void add_others(trellis_sweep *sweep, const wv_context_weights *w, int c,
                       int s, int x) {
  const subband_shape *shape = &sweep->shape[s], *parent = shape - 3;
  const int orientation = (s - 1) % 3;
  const ptrdiff_t at = x * shape->colStride;
  const uint32_t before2[4] = {w->before2[0], w->before2[1], w->before2[1], 0};
  const uint32_t sibling[4] = {w->sibling[0], w->sibling[1], w->sibling[2], 0};
  const uint32_t sibling2[4] = {w->sibling2[0], w->sibling2[1], w->sibling2[2],
                                0};
  if (has_levels(sweep, c, s - 3))
    add_parent(sweep->others, sweep->parentSum,
               levels_of(sweep, c)->level + parent->planeStart +
                   (x >> 1) * parent->colStride,
               parent->colStride,
               x & 1 ? parent->colStride : -parent->colStride, w->parent,
               parent->rows);
  if (has_levels(sweep, c - 1, s))
    add_around(sweep->others,
               levels_of(sweep, c - 1)->level + shape->planeStart + at,
               shape->colStride, w->before, shape->rows);
  if (has_levels(sweep, c - 2, s))
    add_around(sweep->others,
               levels_of(sweep, c - 2)->level + shape->planeStart + at,
               shape->colStride, before2, shape->rows);
  if (orientation > 0 && has_levels(sweep, c, s - 1))
    add_around(sweep->others,
               levels_of(sweep, c)->level + shape[-1].planeStart + at,
               shape->colStride, sibling, shape->rows);
  if (orientation > 1 && has_levels(sweep, c, s - 2))
    add_around(sweep->others,
               levels_of(sweep, c)->level + shape[-2].planeStart + at,
               shape->colStride, sibling2, shape->rows);
}

// Sets the expected size of all the levels of a subband, as wv_contexts_plain()
// does for half a row, but with no strips
static void expect_subband(trellis_sweep *sweep, const wv_context_weights *w,
                           int c, int s) {
  const subband_shape *shape = &sweep->shape[s];
  const ptrdiff_t next = shape->colStride;
  const component_levels *levels = levels_of(sweep, c);
  const uint16_t *level = levels->level + shape->planeStart;
  uint32_t *expected = levels->expected + shape->planeStart;
  for (int x = 0; x < shape->cols; ++x, level += next, expected += next) {
    const int odd = x & 1;
    for (int y = 0; y < shape->rows; ++y)
      sweep->others[y] = w->bias;
    add_others(sweep, w, c, s, x);
    add_own(expected, sweep->others, level, next, w->offset[odd], w->gain[odd],
            w->own[odd], shape->rows);
  }
}

// levels in and out

// The levels of a component and the scales of its subbands
static void load_component(trellis_sweep *sweep, int c) {
  const component_levels *to = levels_of(sweep, c);
  const price_tables *tables = sweep->tables;
  for (int s = 1; s <= 3 * sweep->tile->depths; ++s) {
    const subband_shape *shape = &sweep->shape[s];
    const size_t cols = (size_t)shape->cols, count = (size_t)shape->rows * cols;
    const uint16_t *levels =
        sweep->levels + shape->levelStart + (size_t)c * count;
    const uint8_t *quantizers =
        sweep->quantizers + shape->levelStart + (size_t)c * count;
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i)
      sum += levels[i];
    sweep->scale[c][s] = wve_scale_of(sum, count);
    if (sum == 0)
      continue;
    for (int first = 0; first < shape->cols; first += STRIP)
      for (int y = 0; y < shape->rows; ++y)
        for (int x = first; x < wv_min(first + STRIP, shape->cols); ++x) {
          const size_t from = (size_t)y * cols + (size_t)x;
          const size_t at =
              shape->planeStart + (size_t)(x * shape->colStride + y);
          const int level = wv_min(levels[from], WV_CONTEXT_CLIP);
          to->level[at] = (uint16_t)level;
          to->laterContext[at] = tables->laterContext[level];
          to->laterRow[at] = (uint8_t)(tables->laterRow[level] +
                                       (quantizers[from] & 1) * LOOKUP);
        }
  }
}

static uint32_t to_magnitude(float a) {
  return (uint32_t)((a > 0 ? a < LARGEST ? a : LARGEST : 0) * FRACTION + .5f);
}

// Where column x of the subband begins in the arrays of wve_trellis
static size_t packed_start(const subband_search *search, int x) {
  const subband_shape *shape = search->shape;
  return shape->levelStart +
         (size_t)search->component * (size_t)shape->rows * (size_t)shape->cols +
         (size_t)x;
}

static void read_strip(const trellis_sweep *sweep, const subband_search *search,
                       int x, int cols) {
  const subband_shape *shape = search->shape;
  const float *from = sweep->magnitudes + packed_start(search, x);
  for (int y = 0; y < shape->rows; ++y, from += shape->cols)
    for (int i = 0; i < cols; ++i)
      sweep->stripMagnitude[i * shape->colStride + y] = to_magnitude(from[i]);
}

static void write_strip(const trellis_sweep *sweep,
                        const subband_search *search, int x, int cols) {
  const subband_shape *shape = search->shape;
  uint16_t *levels = sweep->levels + packed_start(search, x);
  uint8_t *quantizers = sweep->quantizers + packed_start(search, x);
  for (int y = 0; y < shape->rows;
       ++y, levels += shape->cols, quantizers += shape->cols)
    for (int i = 0; i < cols; ++i) {
      levels[i] = sweep->stripLevel[i * shape->colStride + y];
      quantizers[i] = sweep->stripQuantizer[i * shape->colStride + y];
    }
}

// later levels

// What the later levels would cost if this one were lowest, lowest + 1, + 2 and
// + 3. Their expected size loses the level that is there now and gets each of
// these.
static void sum_later_bits_plain(const column *col, const later_column *later,
                                 int count, const uint8_t *laterBits, int from,
                                 int to) {
  memset(col->laterBits + from, 0,
         (size_t)(to - from) * sizeof(*col->laterBits));
  for (; count > 0; --count, ++later)
    for (int y = from; y < to; ++y) {
      const int at = y * later->rowStep;
      const uint8_t *bits = laterBits + later->laterRow[at];
      const uint32_t without =
          later->expected[at] - later->weight * col->level[y];
      uint32_t expected = (uint32_t)wv_max((int32_t)without, 32);
      expected += later->weight * col->lowest[y];
      for (int i = 0; i < 4; ++i, expected += later->weight) {
        const float f = (float)(int32_t)expected; // as in context_of()
        int32_t context;
        memcpy(&context, &f, sizeof(context));
        context = (context >> 21) - 528 - later->laterContext[at];
        col->laterBits[y][i] += bits[wv_clamp(context, 0, LOOKUP - 1)];
      }
    }
}

// down the rows

static int round_15(int a, int b) { return (a * b + 0x4000) >> 15; }

// What the codes 4 to 7 and the zero cost in a row before their context counts,
// which is the squared error, the floor and the later bits. The cheapest is 0.
static void price_candidates(uint8_t price[5], const candidate_set *set,
                             const int8_t offsets[8], const uint16_t later[4],
                             int fraction) {
  int bits[5], cost[5], least = INT32_MAX;
  for (int i = 0; i < 5; ++i) {
    bits[i] = later[set->laterAt[2 * i] / 2];
    least = wv_min(least, bits[i]);
  }
  for (int i = 0; i < 5; ++i) {
    // 4096 for a level, whose square is 512 and costs SQUARE_COST
    const int error = FRACTION * (set->wholeMinusLevel[i] + fraction -
                                  offsets[set->offsetAt[i]]);
    cost[i] = round_15(round_15(error, error), SQUARE_FACTOR) + set->floor[i] +
              round_15(bits[i] - least, LATER_FACTOR);
  }
  least = cost[0];
  for (int i = 1; i < 5; ++i)
    least = wv_min(least, cost[i]);
  for (int i = 0; i < 5; ++i)
    price[i] = (uint8_t)wv_min(cost[i] - least, 255);
}

// The context of row y after every history, over the one after two zeros
static void contexts_by_history(uint8_t context[16], const column *col,
                                const price_tables *tables, int y) {
  const int above = col->whole[y - 1], alone = col->contextAlone[y];
  const candidate_set *set = candidates_of(tables, above);
  const uint32_t two = col->weightAbove[1] * col->nominal[y - 2];
  memset(context, 0, 16);
  context[8] = (uint8_t)wv_min(context_of(col->expectedAlone[y] + two) - alone,
                               LOOKUP - 1);
  for (int i = 0; i < 4; ++i) {
    const int level = wv_min(above + set->levelMinusWhole[i], WV_CONTEXT_CLIP);
    const uint32_t expected =
        col->expectedAlone[y] + col->weightAbove[0] * (uint32_t)level;
    context[4 + i] = (uint8_t)wv_min(context_of(expected) - alone, LOOKUP - 1);
    context[12 + i] =
        (uint8_t)wv_min(context_of(expected + two) - alone, LOOKUP - 1);
  }
}

// Takes the least cost from all of them, so that they stay in 16 bits
static void lower_costs(uint16_t cost[STATES]) {
  int least = cost[0];
  for (int i = 1; i < STATES; ++i)
    least = wv_min(least, cost[i]);
  for (int i = 0; i < STATES; ++i)
    cost[i] = (uint16_t)(cost[i] - least);
}

// Moves the paths by a row. price is by quantizer, for a zero, a level with an
// even half and one with an odd half, and by history. A zero and an even half
// lead to the same state, so every state has two ways in and the cheaper wins.
static void advance_paths(state_paths *paths, uint8_t choice[STATES],
                          uint8_t price[2][3][16]) {
  uint16_t cost[STATES];
  for (int state = 0; state < STATES; ++state) {
    const int q = state & 1, history = paths->history[state];
    const int zero = price[q][0][history], even = price[q][1][history];
    const int to = wv_next_state(state, 0);
    cost[to] = (uint16_t)(paths->cost[state] + wv_min(zero, even));
    choice[to] = (uint8_t)((zero < even ? 0 : 5 - q) | (history & 4) << 1);
  }
  for (int state = 0; state < STATES; ++state) {
    const int q = state & 1, history = paths->history[state];
    const int odd = paths->cost[state] + price[q][2][history];
    const int to = wv_next_state(state, 1);
    if (odd < cost[to]) {
      cost[to] = (uint16_t)odd;
      choice[to] = (uint8_t)((7 - q) | (history & 4) << 1);
    }
  }
  memcpy(paths->cost, cost, sizeof(cost));
  memcpy(paths->history, choice, STATES);
}

static void search_rows_plain(state_paths *paths, const column *col,
                              const price_tables *tables,
                              const int8_t (*offsets)[8], int from, int to) {
  for (int y = from; y < to; ++y) {
    const candidate_set *set = candidates_of(tables, col->whole[y]);
    uint8_t context[16], price[5], total[2][3][16];
    if (((y - from) & 63) == 0)
      lower_costs(paths->cost);
    price_candidates(
        price, col->mayHaveLevel[y] ? set : &tables->candidates[WHOLES],
        offsets[col->context[y]], col->laterBits[y], col->fraction[y]);
    contexts_by_history(context, col, tables, y);
    for (int q = 0; q < 2; ++q) {
      const uint8_t *row = tables->contextPrice + col->contextAlone[y];
      const uint8_t *zero = row + q * HALVES * PRICE_ROW;
      const uint8_t *even = row + set->priceStart[1 - q];
      const uint8_t *odd = row + set->priceStart[3 - q];
      for (int i = 0; i < 16; ++i) {
        const int k = context[i];
        total[q][0][i] = (uint8_t)wv_min(zero[k] + price[4], 255);
        total[q][1][i] = (uint8_t)wv_min(even[k] + price[1 - q], 255);
        total[q][2][i] = (uint8_t)wv_min(odd[k] + price[3 - q], 255);
      }
    }
    advance_paths(paths, col->choice[y], total);
  }
}

static const trellis_kernels plain = {sum_later_bits_plain, search_rows_plain};

#define VEC_FILE "codecs/wavelet/encode/trellis_vec.h"
#include "codecs/wavelet/vec_each.h"
VEC_PICK(pick_kernels, trellis_kernels, path, plain)

// a column

static void split_magnitudes(const column *restrict col, int rows) {
  const uint32_t *restrict magnitude = col->magnitude;
  uint16_t *restrict whole = col->whole, *restrict lowest = col->lowest;
  uint16_t *restrict nominal = col->nominal;
  uint8_t *restrict fraction = col->fraction;
  for (int y = 0; y < rows; ++y) {
    const uint32_t a = magnitude[y], w = a / FRACTION;
    const uint32_t nearest = (a + FRACTION / 2) / FRACTION;
    const uint32_t under = w > 0 ? w - 1 : 0;
    whole[y] = (uint16_t)w;
    fraction[y] = (uint8_t)(a % FRACTION);
    lowest[y] = (uint16_t)(under < WV_CONTEXT_CLIP ? under : WV_CONTEXT_CLIP);
    nominal[y] = (uint16_t)(nearest < 1                 ? 1
                            : nearest < WV_CONTEXT_CLIP ? nearest
                                                        : WV_CONTEXT_CLIP);
  }
}

static void take_away_above(uint32_t *restrict alone,
                            const uint32_t *restrict expected,
                            const uint16_t *restrict level,
                            const uint32_t weight[2], int rows) {
  const uint32_t one = weight[0], two = weight[1];
  for (int y = 0; y < rows; ++y) {
    const uint32_t v = expected[y] - one * level[y - 1] - two * level[y - 2];
    alone[y] = v > 32 ? v : 32;
  }
}

// Points the column at column x and says which rows may have a level
static void open_column(trellis_sweep *sweep, const subband_search *search,
                        int x) {
  const subband_shape *shape = search->shape;
  const ptrdiff_t at = (ptrdiff_t)shape->planeStart + x * shape->colStride;
  const uint32_t *own = search->weights.own[x & 1];
  const int rows = shape->rows;
  column *col = &sweep->column;
  col->weightAbove[0] = own[0];
  col->weightAbove[1] = own[2];
  col->magnitude = sweep->stripMagnitude + x % STRIP * shape->colStride;
  col->level = search->levels->level + at;
  col->expected = search->levels->expected + at;
  split_magnitudes(col, rows);
  take_away_above(col->expectedAlone, col->expected, col->level,
                  col->weightAbove, rows);
  to_contexts(col->context, col->expected, rows);
  to_contexts(col->contextAlone, col->expectedAlone, rows);
  for (int y = 0; y < rows; ++y)
    col->mayHaveLevel[y] =
        col->magnitude[y] >= search->smallest[col->contextAlone[y]];
}

// The runs of rows to search, each with the TAIL that its last level changes.
// The rest of the column stays empty.
static int find_runs(row_run *runs, const uint8_t *mayHaveLevel, int rows) {
  int count = 0;
  for (int y = 0; y < rows; ++y) {
    int end = y + 1;
    if (!mayHaveLevel[y])
      continue;
    for (int i = end; i < wv_min(end + TAIL + JUMP, rows); ++i)
      if (mayHaveLevel[i])
        end = i + 1;
    end = wv_min(end + TAIL, rows);
    runs[count].from = y;
    runs[count++].to = end;
    y = end - 1;
  }
  return count;
}

static later_column *add_later_column(later_column *later,
                                      const component_levels *levels,
                                      ptrdiff_t at, uint32_t weight,
                                      int rowStep) {
  later->expected = levels->expected + at;
  later->laterRow = levels->laterRow + at;
  later->laterContext = levels->laterContext + at;
  later->weight = weight;
  later->rowStep = rowStep;
  return later + 1;
}

// The later levels that have column x in their contexts, but for some that see
// little of it. Those over a border fall on the zeros, whose bits never change.
// The levels under one of the same column are not here, the paths know them.
static int find_later_columns(later_column *later, const subband_search *search,
                              int x) {
  const later_column *first = later;
  const ptrdiff_t next = search->shape->colStride;
  const ptrdiff_t at = (ptrdiff_t)search->shape->planeStart + x * next;
  const int odd = x & 1;
  for (int side = -1; side < 2; side += 2) {
    if (!odd)
      later = add_later_column(later, search->levels, at + side * next,
                               search->weights.own[1][4], 1);
    later = add_later_column(later, search->levels, at + side * next + 1,
                             search->weights.own[!odd][1], 1);
    later = add_later_column(later, search->levels, at + 2 * side * next + 1,
                             search->weights.own[odd][3], 1);
  }
  for (int i = 0; i < search->laterCount; ++i) {
    const later_subband *band = &search->later[i];
    const ptrdiff_t start = (ptrdiff_t)band->shape->planeStart;
    const ptrdiff_t stride = band->shape->colStride;
    if (band->shape->rows == search->shape->rows) {
      later = add_later_column(later, band->levels, start + x * stride,
                               band->weight[odd], 1);
      continue;
    }
    for (int right = 0; right < 2; ++right)
      for (int down = 0; down < 2; ++down)
        later = add_later_column(later, band->levels,
                                 start + (2 * x + right) * stride + down,
                                 band->weight[right], 2);
  }
  return (int)(later - first);
}

// The later bits of the rows that need them, in blocks of 16
static void sum_later_bits(const trellis_sweep *sweep,
                           const subband_search *search, int x) {
  const column *col = &sweep->column;
  const int rows = search->shape->rows;
  later_column later[MAX_LATER];
  const int count = find_later_columns(later, search, x);
  int from = 0;
  while (from < rows) {
    int to = from;
    while (to < rows &&
           memchr(col->mayHaveLevel + to, 1, (size_t)wv_min(16, rows - to)))
      to += 16;
    if (to > from)
      sweep->kernels->sum_later_bits(col, later, count,
                                     sweep->tables->laterBits, from, to);
    from = to + 16;
  }
}

// Zeros that begin in a state with these quantizers. There may be none between
// two runs or after the last one. count is never negative, but gcc cannot see
// it and warns about the size of the memset.
static void fill_zeros(uint8_t *quantizer, uint8_t *code,
                       const uint8_t *zeroQuantizers, int count) {
  if (count <= 0)
    return;
  memset(code, 0, (size_t)count);
  for (int i = 0; i < count; i += 2 * ZERO_PERIOD)
    memcpy(quantizer + i, zeroQuantizers,
           (size_t)wv_min(2 * ZERO_PERIOD, count - i));
}

// All the paths take the same zeros, they only change places
static void jump_zeros(state_paths *paths, const uint8_t stateBefore[STATES]) {
  uint16_t cost[STATES];
  for (int i = 0; i < STATES; ++i)
    cost[i] = paths->cost[stateBefore[i]];
  memcpy(paths->cost, cost, sizeof(cost));
  memset(paths->history, 0, STATES);
}

// The cheapest path from the last row back to the first one, as the codes of
// the column and the quantizers of its rows
static void trace_back(const trellis_sweep *sweep, uint8_t *quantizer,
                       const state_paths *paths, int runs, int rows) {
  const price_tables *tables = sweep->tables;
  const column *col = &sweep->column;
  int state = 0, end = sweep->runs[runs - 1].to;
  for (int i = 1; i < STATES; ++i)
    state = paths->cost[i] < paths->cost[state] ? i : state;
  fill_zeros(quantizer + end, col->code + end, tables->zeroQuantizers[state],
             rows - end);
  for (int i = runs - 1; i >= 0; --i) {
    const row_run *run = &sweep->runs[i];
    int zeros;
    for (int y = run->to - 1; y >= run->from; --y) {
      const int code = col->choice[y][state];
      // the step of advance_paths() the other way, code & 2 is an odd half
      state = (state & 15) << 1 ^ (state >> 4) * 5 ^ (code & 2) << 2;
      col->code[y] = (uint8_t)code;
      quantizer[y] = state & 1;
    }
    end = i > 0 ? run[-1].to : 0;
    zeros = run->from - end;
    state = tables->stateBefore[zeros % ZERO_PERIOD][state];
    fill_zeros(quantizer + end, col->code + end, tables->zeroQuantizers[state],
               zeros);
  }
}

static void search_runs(const trellis_sweep *sweep,
                        const subband_search *search, uint8_t *quantizer,
                        int runs) {
  const row_run *run = sweep->runs;
  state_paths paths = {{0}, {0}};
  for (int i = 1; i < STATES; ++i)
    paths.cost[i] = FAR;
  for (int i = 0; i < runs; ++i, ++run) {
    if (i > 0)
      jump_zeros(
          &paths,
          sweep->tables->stateBefore[(run->from - run[-1].to) % ZERO_PERIOD]);
    sweep->kernels->search_rows(&paths, &sweep->column, sweep->tables,
                                search->offsets, run->from, run->to);
  }
  trace_back(sweep, quantizer, &paths, runs, search->shape->rows);
}

// Codes to levels, and how they differ from those of the last sweep, which they
// replace. Returns their sum.
static uint32_t take_levels(uint16_t *restrict found, int32_t *restrict change,
                            uint16_t *restrict level,
                            const uint8_t *restrict code,
                            const uint16_t *restrict whole, uint32_t *changed,
                            int rows) {
  uint32_t sum = 0, any = 0;
  for (int y = 0; y < rows; ++y) {
    const int w = whole[y], candidate = w - 1 + ((code[y] - w) & 3);
    const int v = code[y] & 4 ? (candidate > 0 ? candidate : 0) : 0;
    const int clipped = v < WV_CONTEXT_CLIP ? v : WV_CONTEXT_CLIP;
    found[y] = (uint16_t)v;
    change[y] = clipped - level[y];
    level[y] = (uint16_t)clipped;
    any |= (uint32_t)change[y];
    sum += (uint32_t)v;
  }
  *changed = any;
  return sum;
}

static void add_change(uint32_t *restrict expected,
                       const int32_t *restrict change, uint32_t weight,
                       int rows) {
  for (int y = 0; y < rows; ++y)
    expected[y] += weight * (uint32_t)change[y];
}

// The expected sizes of the subband follow the new levels of column x
static void spread_change(const column *col, const subband_search *search,
                          int x) {
  const uint32_t(*own)[5] = search->weights.own;
  const ptrdiff_t next = search->shape->colStride;
  const int odd = x & 1, rows = search->shape->rows;
  for (int side = -1; side < 2; side += 2) {
    uint32_t *beside = col->expected + side * next;
    if (!odd)
      add_change(beside, col->change, own[1][4], rows);
    add_change(beside + 1, col->change, own[!odd][1], rows);
    add_change(beside + side * next + 1, col->change, own[odd][3], rows);
  }
  add_change(col->expected + 1, col->change, own[odd][0], rows);
  add_change(col->expected + 2, col->change, own[odd][2], rows);
}

// Puts the levels of the best path in the planes and returns their sum
static uint32_t close_column(const trellis_sweep *sweep,
                             const subband_search *search, uint16_t *found,
                             const uint8_t *quantizer, int x) {
  const column *col = &sweep->column;
  const price_tables *tables = sweep->tables;
  const size_t at =
      search->shape->planeStart + (size_t)(x * search->shape->colStride);
  uint8_t *laterContext = search->levels->laterContext + at;
  uint8_t *laterRow = search->levels->laterRow + at;
  const int rows = search->shape->rows;
  uint32_t changed;
  const uint32_t sum = take_levels(found, col->change, col->level, col->code,
                                   col->whole, &changed, rows);
  if (changed)
    spread_change(col, search, x);
  for (int y = 0; y < rows; ++y) {
    laterContext[y] = tables->laterContext[col->level[y]];
    laterRow[y] =
        (uint8_t)(tables->laterRow[col->level[y]] + quantizer[y] * LOOKUP);
  }
  return sum;
}

// Finds the levels of column x and returns their sum
static uint32_t search_column(trellis_sweep *sweep,
                              const subband_search *search, int x) {
  const ptrdiff_t inStrip = x % STRIP * search->shape->colStride;
  uint8_t *quantizer = sweep->stripQuantizer + inStrip;
  const int rows = search->shape->rows;
  int runs;
  open_column(sweep, search, x);
  runs = find_runs(sweep->runs, sweep->column.mayHaveLevel, rows);
  if (runs > 0) {
    sum_later_bits(sweep, search, x);
    search_runs(sweep, search, quantizer, runs);
  } else {
    fill_zeros(quantizer, sweep->column.code, sweep->tables->zeroQuantizers[0],
               rows);
  }
  return close_column(sweep, search, sweep->stripLevel + inStrip, quantizer, x);
}

// a subband

// For the levels 1 to 4 and then for odd and even ones
static void set_offsets(subband_search *search) {
  for (int k = 0; k < CONTEXTS; ++k) {
    search->offsets[k][0] = search->offsets[k][7] = 0;
    for (int i = 1; i < 7; ++i)
      search->offsets[k][i] = wvt_offset[i & 1][k >> 2][(i - 1) >> 1];
  }
}

// A level of value v takes 2 a v - v^2 of squared error away from a zero, for a
// magnitude a, and costs WVE_BIT_PRICE times its bits. From the smallest a on,
// level 1 or level 2 loses less than EMPTY_LOSS. The offset of level 1 has its
// sign turned over here. This lowers the limit of some contexts, so a few more
// rows are searched and none is missed.
static void set_smallest(subband_search *search, const price_tables *tables) {
  for (int k = 0; k < CONTEXTS; ++k) {
    const double value = 1 - search->offsets[k][1] / 64.;
    double price[2], one, two, a;
    for (int q = 0; q < 2; ++q)
      price[q] = WVE_BIT_PRICE *
                 (bits_of_half(tables->symbolBits[q][k], k, 1) -
                  bits_of_half(tables->symbolBits[q][k], k, 0)) /
                 256;
    one = (value * value + price[1] - EMPTY_LOSS) / (2 * value);
    two = (4 + price[0] - EMPTY_LOSS) / 4;
    a = one < two ? one : two;
    search->smallest[k] =
        (uint8_t)(a > 0 ? a < 1 ? ceil(a * FRACTION) : FRACTION : 0);
  }
}

// Adds a subband that has this one in its contexts. The weight for the level at
// the same position is at weightAt in its row of wvt_weight.
static void add_later_subband(subband_search *search, trellis_sweep *sweep,
                              int c, int s, int weightAt) {
  const uint32_t *row = wvt_weight[wv_weight_row(s, sweep->tile->depths)];
  later_subband *later = &search->later[search->laterCount];
  if (!has_levels(sweep, c, s))
    return;
  later->levels = levels_of(sweep, c);
  later->shape = &sweep->shape[s];
  wv_neighbour_weights(later->weight, row + weightAt, 1, sweep->scale[c][s],
                       sweep->scale[search->component][search->subband]);
  later->weight[1] = later->weight[0] * wv_odd_gain(row) >> 10;
  ++search->laterCount;
}

// The other subbands of the same depth that come after, the same one of the
// next component and the finer one with the same orientation
static void find_later_subbands(subband_search *search, trellis_sweep *sweep) {
  const int c = search->component, s = search->subband;
  const int orientation = (s - 1) % 3;
  search->laterCount = 0;
  if (orientation < 2)
    add_later_subband(search, sweep, c, s + 1, 11);
  if (orientation < 1)
    add_later_subband(search, sweep, c, s + 2, 14);
  if (c + 1 < sweep->tile->components)
    add_later_subband(search, sweep, c + 1, s, 5);
  if (s + 3 <= 3 * sweep->tile->depths)
    add_later_subband(search, sweep, c, s + 3, 2);
}

static void start_subband(subband_search *search, trellis_sweep *sweep, int c,
                          int s) {
  search->component = c;
  search->subband = s;
  search->shape = &sweep->shape[s];
  search->levels = levels_of(sweep, c);
  search->weights = get_weights(sweep, c, s);
  expect_subband(sweep, &search->weights, c, s);
  find_later_subbands(search, sweep);
  set_offsets(search);
  set_smallest(search, sweep->tables);
}

static void sweep_subband(trellis_sweep *sweep, int c, int s) {
  subband_search search;
  uint64_t sum = 0;
  start_subband(&search, sweep, c, s);
  for (int x = 0; x < search.shape->cols; x += STRIP) {
    const int cols = wv_min(STRIP, search.shape->cols - x);
    read_strip(sweep, &search, x, cols);
    for (int i = 0; i < cols; ++i)
      sum += search_column(sweep, &search, x + i);
    write_strip(sweep, &search, x, cols);
  }
  sweep->scale[c][s] = wve_scale_of(sum, (size_t)search.shape->rows *
                                             (size_t)search.shape->cols);
}

// A subband without levels stays so, and zeros do not leave state 0
static void skip_subband(const trellis_sweep *sweep, int c, int s) {
  const subband_shape *shape = &sweep->shape[s];
  const size_t count = (size_t)shape->rows * (size_t)shape->cols;
  memset(sweep->quantizers + shape->levelStart + (size_t)c * count, 0, count);
}

// the sweep

size_t wve_trellis_work(const wv_tile *tile) {
  trellis_sweep sweep;
  memset(&sweep, 0, sizeof(sweep));
  sweep.tile = tile;
  return WV_ROUND_UP(sizeof(sweep)) + set_memory(&sweep, NULL) + WV_ALIGN;
}

static void start_component(trellis_sweep *sweep, int c) {
  load_component(sweep, c);
  for (int s = 1; s <= 3 * sweep->tile->depths; ++s)
    if (has_levels(sweep, c, s)) {
      const wv_context_weights weights = get_weights(sweep, c, s);
      expect_subband(sweep, &weights, c, s);
    }
}

// The next component is always ready, because its bits are later bits here
void wve_trellis(uint16_t *levels, uint8_t *quantizers, const float *magnitudes,
                 const wv_tile *tile, void *work) {
  uint8_t *base = wv_aligned(work);
  trellis_sweep *sweep = (trellis_sweep *)base;
  memset(sweep, 0, sizeof(*sweep));
  sweep->tile = tile;
  sweep->magnitudes = magnitudes;
  sweep->levels = levels;
  sweep->quantizers = quantizers;
  sweep->kernels = pick_kernels();
  set_memory(sweep, base + WV_ROUND_UP(sizeof(*sweep)));
  set_tables(sweep->tables);
  clear_planes(sweep);
  start_component(sweep, 0);
  for (int c = 0; c < tile->components; ++c) {
    if (c + 1 < tile->components)
      start_component(sweep, c + 1);
    for (int s = 1; s <= 3 * tile->depths; ++s)
      if (has_levels(sweep, c, s))
        sweep_subband(sweep, c, s);
      else
        skip_subband(sweep, c, s);
  }
}
