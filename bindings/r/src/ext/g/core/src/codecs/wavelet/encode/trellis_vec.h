// The search of the levels in vectors. Part of trellis.c, where vec_each.h
// compiles it once for every instruction set. SSE2 cannot look up bytes in a
// table and takes the plain functions.
//
// Every function here repeats the plain one of the same name in trellis.c, and
// has to give the same numbers, also when two paths cost the same.
//
//   X(sum_later_bits)       sum_later_bits_plain, 32 rows at once
//   X(price_candidates)     price_candidates
//   X(contexts_by_history)  contexts_by_history
//   X(lower_costs)          lower_costs
//   X(advance_paths)        advance_paths, the 32 states at once
//   X(search_rows)          search_rows_plain
//
// The vectors may read up to PAD rows past the column. What comes out of those
// rows is never used.

#if HAS_ALL

// later bits

// 32 rows of a later column
typedef struct {
  V expected[4], laterContext, laterRow;
} X(later_rows);

// Every other byte of 64
HELPER V X(even_bytes)(const uint8_t *p) {
  const V low = v_set16(255);
  return v_join(h_pack_u16(v_and(v_load(p), low)),
                h_pack_u16(v_and(v_load(p + 32), low)));
}

// The first context gets 16 more, because v_octave8 gives a context plus 16
HELPER X(later_rows) X(load_later)(const later_column *later, int y) {
  const uint32_t *expected = later->expected + y * later->rowStep;
  const uint8_t *context = later->laterContext + y * later->rowStep;
  const uint8_t *row = later->laterRow + y * later->rowStep;
  X(later_rows) r;
  if (later->rowStep == 1) {
    for (int i = 0; i < 4; ++i)
      r.expected[i] = v_load(expected + 8 * i);
    r.laterContext = v_load(context);
    r.laterRow = v_load(row);
  } else {
    for (int i = 0; i < 4; ++i)
      r.expected[i] =
          v_low32(v_load(expected + 16 * i), v_load(expected + 16 * i + 8));
    r.laterContext = X(even_bytes)(context);
    r.laterRow = X(even_bytes)(row);
  }
  r.laterContext = v_sat_add_u8(r.laterContext, v_set8(16));
  return r;
}

// Turns four sums of 32 rows, with the even and the odd rows apart, into a row
// of four sums for each
HELPER void X(store_sums)(uint16_t (*to)[4], const V even[4], const V odd[4]) {
  for (int i = 0; i < 2; ++i, to += 8) {
    V s[4];
    for (int k = 0; k < 4; ++k)
      s[k] = i ? v_zip_hi16(even[k], odd[k]) : v_zip_lo16(even[k], odd[k]);
    const V a = v_zip_lo16(s[0], s[1]), b = v_zip_hi16(s[0], s[1]);
    const V c = v_zip_lo16(s[2], s[3]), d = v_zip_hi16(s[2], s[3]);
    const V r0 = v_zip_lo32(a, c), r1 = v_zip_hi32(a, c);
    const V r2 = v_zip_lo32(b, d), r3 = v_zip_hi32(b, d);
    v_store(to, v_lows(r0, r1));
    v_store(to + 4, v_lows(r2, r3));
    v_store(to + 16, v_highs(r0, r1));
    v_store(to + 20, v_highs(r2, r3));
  }
}

KERNEL void X(sum_later_bits)(const column *col, const later_column *later,
                              int count, const uint8_t *laterBits, int from,
                              int to) {
  const V last = v_set8(LOOKUP - 1), least = v_set32(32), low = v_set16(255);
  for (int y = from; y < to; y += 32) {
    V level[4], lowest[4], even[4], odd[4];
    for (int i = 0; i < 4; ++i) {
      level[i] = v_wide_u16(h_load(col->level + y + 8 * i));
      lowest[i] = v_wide_u16(h_load(col->lowest + y + 8 * i));
      even[i] = odd[i] = v_zero();
    }
    for (int j = 0; j < count; ++j) {
      const X(later_rows) r = X(load_later)(later + j, y);
      const V weight = v_set32((int)later[j].weight);
      // when all these levels are 0 the first two rows of the table are enough
      const int small = !v_any(v_and(r.laterRow, v_set8(0xc0)));
      V v[4];
      for (int i = 0; i < 4; ++i) {
        v[i] = v_sub32(r.expected[i], v_mul32(level[i], weight));
        v[i] = v_add32(v_max_s32(v[i], least), v_mul32(lowest[i], weight));
      }
      for (int k = 0; k < 4; ++k) {
        const V context = v_octave8(v[0], v[1], v[2], v[3]);
        const V entry = v_min_u8(v_sat_sub_u8(context, r.laterContext), last);
        const V at = v_add8(entry, r.laterRow);
        const V bits =
            small ? v_look(laterBits, 64, at) : v_look(laterBits, 256, at);
        even[k] = v_add16(even[k], v_and(bits, low));
        odd[k] = v_add16(odd[k], v_shr16(bits, 8));
        for (int i = 0; i < 4; ++i)
          v[i] = v_add32(v[i], weight);
      }
    }
    X(store_sums)(col->laterBits + y, even, odd);
  }
}

// down the rows

HELPER H X(price_candidates)(const candidate_set *set, const int8_t offsets[8],
                             const uint16_t later[4], int fraction) {
  const V offset =
      v_wide_s8(h_look(h_load8(offsets), h_load8(set->offsetAt)));
  const V away = v_add16(v_half(h_load(set->wholeMinusLevel)),
                         v_set16(fraction));
  const V error = v_shl16(v_sub16(away, offset), 6);
  V bits = v_half(h_look(h_load8(later), h_load(set->laterAt)));
  V cost = v_mulr16(v_mulr16(error, error), v_set16(SQUARE_FACTOR));
  bits = v_sub16(bits, v_least_u16(v_low(bits)));
  cost = v_add16(cost, v_half(h_load(set->floor)));
  cost = v_add16(cost, v_mulr16(bits, v_set16(LATER_FACTOR)));
  return h_pack_u16(v_sub16(cost, v_least_u16(v_low(cost))));
}

// alone is expected without the two levels above, two what a level two rows up
// adds to it
HELPER H X(contexts_by_history)(uint32_t alone, uint32_t two, int contextAlone,
                                int above, const candidate_set *set,
                                uint32_t weightAbove) {
  const V level = v_min_u16(
      v_add16(v_set16(above), v_half(h_load8(set->levelMinusWhole))),
      v_set16(WV_CONTEXT_CLIP));
  const V one = v_mul32(v_wide_u16(v_low(level)), v_set32((int)weightAbove));
  const V a = v_add32(v_set32((int)alone), v_join(h_zero(), v_low(one)));
  const V b = v_add32(a, v_set32((int)two));
  const H context = v_low(v_octave8(a, b, a, b));
  return h_min_u8(h_sub8(context, h_set8(contextAlone + 16)),
                  h_set8(LOOKUP - 1));
}

// The price of a level by history, for quantizer 0 and then for quantizer 1. i
// and j are the places of their candidates in price.
HELPER V X(prices_by_history)(const uint8_t *row0, const uint8_t *row1,
                              H context, H price, int i, int j) {
  return v_sat_add_u8(
      v_look32(row0, row1, context),
      v_look16(v_join(price, price), v_join(h_set8(i), h_set8(j))));
}

// The first half of every vector has the even states, the ones of quantizer 0,
// and the second half the odd ones. cost[1] has the states over 15.
typedef struct {
  V cost[2], history;
} X(sorted_paths);

HELPER void X(lower_costs)(X(sorted_paths) * paths) {
  const V a = v_min_u16(paths->cost[0], paths->cost[1]);
  const V b = v_min_u16(v_half(v_low(a)), v_half(v_high(a)));
  const V least = v_least_u16(v_low(b));
  paths->cost[0] = v_sub16(paths->cost[0], least);
  paths->cost[1] = v_sub16(paths->cost[1], least);
}

// Costs from the place of the state that they leave to the one that they reach
HELPER void X(move_costs)(V to[2], V a, V b) {
  static const uint8_t order[32] = {0, 1,  4,  5,  8,  9, 12, 13, 2,  3,  6,
                                    7, 10, 11, 14, 15, 4, 5,  0,  1,  12, 13,
                                    8, 9,  6,  7,  2,  3, 14, 15, 10, 11};
  a = v_look16(a, v_load(order));
  b = v_look16(b, v_load(order));
  const V even = v_zip_lo64(a, b), odd = v_zip_hi64(a, b);
  to[0] = v_lows(even, odd);
  to[1] = v_highs(even, odd);
}

// A level with an odd half goes where the even one of another state goes, the
// state with bit 3 the other way. So the costs of the odd ones trade places,
// both ways into a state meet in a lane and the cheaper one moves on.
HELPER void X(advance_paths)(X(sorted_paths) * paths, uint8_t choice[STATES],
                             V zero, V even, V odd) {
  // The states over 15 come out in pairs that have changed places
  static const uint8_t pairs[32] = {0,  1,  2,  3,  4,  5, 6,  7,  8,  9, 10,
                                    11, 12, 13, 14, 15, 2, 3,  0,  1,  6, 7,
                                    4,  5,  10, 11, 8,  9, 14, 15, 12, 13};
  const V none = v_zero(), history = paths->history;
  // 8 for a path whose last level is not 0
  const V before = v_and(v_add8(history, history), v_set8(8));
  const V z = v_look16(zero, history), e = v_look16(even, history);
  const V o = v_look16(odd, history), low = v_min_u8(z, e);
  const V even_code = v_join(h_set8(5), h_set8(4));
  const V odd_code = v_join(h_set8(7), h_set8(6));
  const V from_even = v_or(before, v_and(v_eq8(low, e), even_code));
  const V from_odd = v_swap32(v_or(before, odd_code));
  const V a0 = v_add16(paths->cost[0], v_zip_lo8(low, none));
  const V a1 = v_add16(paths->cost[1], v_zip_hi8(low, none));
  const V b0 = v_swap64(v_add16(paths->cost[0], v_zip_lo8(o, none)));
  const V b1 = v_swap64(v_add16(paths->cost[1], v_zip_hi8(o, none)));
  const V best0 = v_min_u16(b0, a0), best1 = v_min_u16(b1, a1);
  const V stays = v_unzip8(v_eq16(best0, a0), v_eq16(best1, a1));
  const V to = v_look16(v_select(from_odd, from_even, stays), v_load(pairs));
  v_store(choice, to);
  paths->history = v_split8(to);
  X(move_costs)(paths->cost, best0, best1);
}

KERNEL void X(search_rows)(state_paths *paths, const column *col,
                           const price_tables *tables,
                           const int8_t (*offsets)[8], int from, int to) {
  const candidate_set *above = candidates_of(tables, col->whole[from - 1]);
  const uint32_t one = col->weightAbove[0], two = col->weightAbove[1];
  X(sorted_paths)
  sorted = {
      {v_split16(v_load(paths->cost)), v_split16(v_load(paths->cost + 16))},
      v_split8(v_load(paths->history))};
  uint16_t cost[STATES];
  uint8_t history[STATES];
  for (int y = from; y < to; ++y) {
    const candidate_set *set = candidates_of(tables, col->whole[y]);
    const uint8_t *row = tables->contextPrice + col->contextAlone[y];
    const H price = X(price_candidates)(
        col->mayHaveLevel[y] ? set : &tables->candidates[WHOLES],
        offsets[col->context[y]], col->laterBits[y], col->fraction[y]);
    const H context = X(contexts_by_history)(
        col->expectedAlone[y], two * col->nominal[y - 2], col->contextAlone[y],
        col->whole[y - 1], above, one);
    if (((y - from) & 63) == 0)
      X(lower_costs)(&sorted);
    const V zero = X(prices_by_history)(row, row + HALVES * PRICE_ROW, context,
                                        price, 4, 4);
    const V even = X(prices_by_history)(row + set->priceStart[1],
                                        row + set->priceStart[0], context,
                                        price, 1, 0);
    const V odd = X(prices_by_history)(row + set->priceStart[3],
                                       row + set->priceStart[2], context,
                                       price, 3, 2);
    X(advance_paths)(&sorted, col->choice[y], zero, even, odd);
    above = set;
  }
  v_store(cost, sorted.cost[0]);
  v_store(cost + 16, sorted.cost[1]);
  v_store(history, sorted.history);
  for (int i = 0; i < STATES; ++i) {
    paths->cost[i] = cost[(i & 16) | (i & 1) << 3 | (i >> 1 & 7)];
    paths->history[i] = history[(i & 1) << 4 | i >> 1];
  }
}

static const trellis_kernels X(path) = {X(sum_later_bits), X(search_rows)};
#else
static const trellis_kernels X(path) = {sum_later_bits_plain,
                                        search_rows_plain};
#endif
