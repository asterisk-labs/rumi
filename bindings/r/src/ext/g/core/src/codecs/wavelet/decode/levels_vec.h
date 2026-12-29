// The kernels of levels.c in vectors, part of that file. Each one does what the
// plain function with its name does, on 16 columns at a time, so read that one
// first. They run up to 31 columns past the end of half a row, which halfStride
// and the gap around the rows of the work memory leave free.

// 0 to 15, for the columns under a number
#define COLUMNS16 v_load(column16)
#define COLUMNS8 h_load(column8)

// contexts

// The sum of the columns at the left and at the right
HELPER V X(beside)(const uint16_t *left) {
  return v_add16(v_load(left), v_load(left + 1));
}
HELPER V X(two_rows)(const uint16_t *a, const uint16_t *b) {
  return v_add16(v_load(a), v_load(b));
}

// Adds a and b, each times its own weight of the two in weights
HELPER void X(add_two)(V sum[2], V a, V b, V weights) {
  V duo[2];
  v_duo16(duo, a, b);
  sum[0] = v_madd(sum[0], duo[0], weights);
  sum[1] = v_madd(sum[1], duo[1], weights);
}

HELPER void X(at_most)(V sum[2], int most) {
  sum[0] = v_min_u32(sum[0], v_set32(most));
  sum[1] = v_min_u32(sum[1], v_set32(most));
}

// wv_context_of() of 16 columns. v_octave gives 2^5, the first size with a
// context over 0, as 528.
HELPER H X(contexts_of)(const V size[2]) {
  const V octave[2] = {v_octave(size[0]), v_octave(size[1])};
  const V context = v_sat_sub_u16(v_undo_pack(octave), v_set16(528));
  return h_min_u8(h_pack_u16(context), h_set8(63));
}

// The sums of wv_contexts_plain(), taken in pairs. A pair without weights costs
// a branch and no work.
KERNEL void X(contexts)(uint8_t *context, uint32_t *sums, const uint8_t *state,
                        const wv_context_weights *w, const wv_neighbours *r,
                        int odd, int n) {
  const uint32_t *own = w->own[odd];
#define TWO(a, b) v_duo_set((int)(a), (int)(b))
  const V near_one = TWO(w->parent[2], w->before[0]);
  const V two_a = TWO(w->before2[0], w->sibling[0]);
  const V b_one = TWO(w->sibling2[0], w->before[1]);
  const V one_one = TWO(w->before[2], w->before[3]);
  const V two_a2 = TWO(w->before2[1], w->sibling[1]);
  const V a_b = TWO(w->sibling[2], w->sibling2[1]);
  const V b_b = TWO(w->sibling2[2], 0), sides = TWO(own[4], 0);
  const V up_a = TWO(own[0], own[1]), up_b = TWO(own[2], own[3]);
#undef TWO
  const V gain = v_set32((int)w->gain[odd]), none = v_zero();
  const V offset = v_set32((int)w->offset[odd]);
  if (!w->small) {
    wv_contexts_plain(context, sums, state, w, r, odd, n);
    return;
  }
  for (int i = 0; i < n; i += 16) {
    const ptrdiff_t at = wv_same_column(r, odd) + i;
    const ptrdiff_t left = wv_left_column(r, odd) + i;
    V v[2] = {v_load(r->parentSum + i), v_load(r->parentSum + i + 8)};
    v_undo(v);
    X(add_two)(v, X(two_rows)(r->parentNear + i, r->parentBeside + 2 * odd + i),
               v_load(r->before[0] + at), near_one);
    if (w->before2[0] | w->sibling[0])
      X(add_two)(v, v_load(r->before2[0] + at), v_load(r->sibling[0] + at),
                 two_a);
    if (w->sibling2[0] | w->before[1])
      X(add_two)(v, v_load(r->sibling2[0] + at), X(beside)(r->before[0] + left),
                 b_one);
    if (w->before[2] | w->before[3])
      X(add_two)(v, X(two_rows)(r->before[1] + at, r->before[2] + at),
                 v_add16(X(beside)(r->before[1] + left),
                         X(beside)(r->before[2] + left)),
                 one_one);
    if (w->before2[1] | w->sibling[1])
      X(add_two)(v,
                 v_add16(X(beside)(r->before2[0] + left),
                         X(two_rows)(r->before2[1] + at, r->before2[2] + at)),
                 X(beside)(r->sibling[0] + left), two_a2);
    if (w->sibling[2] | w->sibling2[1])
      X(add_two)(v, X(two_rows)(r->sibling[1] + at, r->sibling[2] + at),
                 X(beside)(r->sibling2[0] + left), a_b);
    if (w->sibling2[2])
      X(add_two)(v, X(two_rows)(r->sibling2[1] + at, r->sibling2[2] + at), none,
                 b_b);
    X(at_most)(v, (1 << 22) - 1);
    if (odd) {
      for (int k = 0; k < 2; ++k)
        v[k] = v_add32(offset, v_shr32(v_mul32(v[k], gain), 10));
      X(add_two)(v, X(beside)(r->self + left), none, sides);
    }
    X(add_two)(v, v_load(r->above + at), X(beside)(r->above + left), up_a);
    X(add_two)(v, v_load(r->above2 + at),
               X(two_rows)(r->above + at - 1, r->above + at + 1), up_b);
    X(at_most)(v, (1 << 24) - 1);
    h_store(context + i, h_or(X(contexts_of)(v),
                              h_shl16(h_and(h_load(state + i), h_set8(1)), 6)));
    if (n - i < 16) {
      // the columns past the end do not count in the sums
      V keep[2];
      v_undo_wide(keep, v_gt16(v_set16(n - i), COLUMNS16));
      v[0] = v_and(v[0], keep[0]);
      v[1] = v_and(v[1], keep[1]);
    }
    v_undo_sums(sums + i / 8, v);
  }
}

// rANS
//
// The states and the next word stay in local variables until
// X(finish), so a kernel that finds something it cannot do leaves rans as it
// was, and the plain function does the whole batch again.

// The low and the high halves of 16 states
typedef struct {
  V lo, hi;
} X(states);

// Loads the states. Returns 0 when the lanes or the words that are left do not
// fill whole vectors.
HELPER int X(begin)(X(states) s[2], const wv_rans *rans, int n) {
  if (rans->lanes < 16 || n < 4 ||
      rans->wordsAt + 2 * (size_t)n + 64 > rans->size)
    return 0;
  for (int i = 0; i < rans->lanes / 16; ++i) {
    const V a = v_load(rans->state + 16 * i);
    const V b = v_load(rans->state + 16 * i + 8);
    s[i].lo = v_low16(a, b);
    s[i].hi = v_low16(v_shr32(a, 16), v_shr32(b, 16));
  }
  return 1;
}

HELPER void X(finish)(wv_rans *rans, const X(states) s[2],
                      const uint8_t *words) {
  for (int i = 0; i < rans->lanes / 16; ++i) {
    const V a = v_zip_lo16(s[i].lo, s[i].hi), b = v_zip_hi16(s[i].lo, s[i].hi);
    v_store(rans->state + 16 * i, v_lows(a, b));
    v_store(rans->state + 16 * i + 8, v_highs(a, b));
  }
  rans->wordsAt = (size_t)(words - rans->src);
}

// The next states, size (x >> 12) + rest, and a word for those that fall under
// 2^16. Only the first left lanes move.
HELPER void X(advance)(X(states) * s, V size, V rest, const uint8_t **words,
                       const wv_level_tables *t, int left) {
  // rest is under size, so this part fits in 16 bits
  const V low = v_add16(v_mul16(size, v_shr16(s->lo, 12)), rest);
  const V high = v_shl16(size, 4), part = v_mul16(high, s->hi);
  const V one = v_eq16(low, low), all = v_add16(part, low);
  const V fits = v_eq16(all, v_sat_add_u16(part, low)); // no carry
  const V up = v_add16(v_sub16(v_mulh_u16(high, s->hi), one), fits);
  V lo = all, hi = up, small = v_eq16(hi, v_zero()), word;
  const uint8_t *next;
  unsigned m;
  if (left < 16) {
    const V on = v_gt16(v_set16(left), COLUMNS16);
    lo = v_select(s->lo, lo, on);
    hi = v_select(s->hi, hi, on);
    small = v_and(small, on);
  }
  m = v_mask16(small);
  next = *words + 2 * t->ones[m & 255];
  word = v_join(h_look16(*words, t->words[m & 255]),
                h_look16(next, t->words[m >> 8]));
  *words = next + 2 * t->ones[m >> 8];
  s->hi = v_select(hi, lo, small);
  s->lo = v_select(lo, word, small);
}

KERNEL void X(binary)(wv_rans *rans, const uint16_t *chance, uint8_t *symbol,
                      int n) {
  const uint8_t *words = rans->src + rans->wordsAt;
  X(states) s[2];
  if (!X(begin)(s, rans, n)) {
    read_binary_plain(rans, chance, symbol, n);
    return;
  }
  for (int i = 0; i < n; i += 16) {
    X(states) *now = &s[i / 16 & (rans->lanes / 16 - 1)];
    const V slot = v_and(now->lo, v_set16(SLOTS - 1));
    const V zero = v_load(chance + i), first = v_gt16(zero, slot);
    const V size = v_select(v_sub16(v_set16(SLOTS), zero), zero, first);
    h_store(symbol + i, h_pack_s16(v_eq16(first, v_zero())));
    X(advance)(now, size, v_sub16(slot, v_andnot(first, zero)), &words,
               rans->tables, n - i);
  }
  X(finish)(rans, s, words);
}

KERNEL void X(symbols)(wv_rans *rans, const uint8_t *context, uint8_t *symbol,
                       int n) {
  const V mask = v_set16(SLOTS - 1);
  const uint8_t *words = rans->src + rans->wordsAt;
  X(states) s[2];
  V least = mask; // of the frequencies
  if (!X(begin)(s, rans, n)) {
    read_symbols_plain(rans, context, symbol, n);
    return;
  }
  for (int i = 0; i < n; i += 16) {
    X(states) *now = &s[i / 16 & (rans->lanes / 16 - 1)];
    const V slot = v_and(now->lo, mask);
    // bucket_of() the states, in the 48 buckets of their contexts
    const V left = v_or(v_andnot(slot, mask), v_set16(1));
    const V first_bucket =
        v_mul16(v_wide_u8(h_load(context + i)), v_set16(WV_BUCKETS));
    V bucket[4], first, size, rest; // split, firstSize, secondSize, second
    v_fetch4(bucket, rans->tables->buckets,
             v_add16(first_bucket, v_sub16(v_octave16(left), v_set16(508))));
    first = v_gt16(bucket[0], slot);
    size = v_select(bucket[2], bucket[1], first);
    rest = v_add16(v_sub16(slot, bucket[0]), v_and(bucket[1], first));
    least = v_min_u16(least, size);
    h_store(symbol + i, h_pack_s16(v_add16(bucket[3], first)));
    X(advance)(now, size, rest, &words, rans->tables, n - i);
  }
  // a size of 0 is a bucket that needs a search
  if (v_any(v_eq16(least, v_zero())))
    read_symbols_plain(rans, context, symbol, n);
  else
    X(finish)(rans, s, words);
}

// magnitudes

#if HAS_ALL
// The next raw bits of 16 columns, count of them each and up to 5, with other
// bits above
HELPER V X(raw)(wv_rans *rans, H count) {
  const H down = h_load(powers_down);
  size_t bits[2];
  h_sums8(bits, count);
  const size_t next = rans->rawBits + bits[0];
  const H v = h_two64(peek(rans, rans->rawBits), peek(rans, next));
  H at = count; // becomes the bit where a column starts
  at = h_add8(at, h_shl64(at, 8));
  at = h_add8(at, h_shl64(at, 16));
  at = h_add8(at, h_shl64(at, 32));
  at = h_shl64(at, 8);
  const H byte =
      h_add8(h_and(h_shr16(at, 3), h_set8(31)), h_two64(0, 0x0808080808080808));
  const H lo = h_look(v, byte), hi = h_look(v, h_add8(byte, h_set8(1)));
  const V r = v_join(h_zip_lo8(lo, hi), h_zip_hi8(lo, hi));
  rans->rawBits = next + bits[1];
  // a shift by the bits under the column, as 2^(7 - bits) and 7 bits down
  return v_shr16(v_mul16(r, v_wide_u8(h_look(down, h_and(at, h_set8(7))))), 7);
}
#endif

// 16 columns with an open symbol go to the plain function, and without tables
// in the vectors also those with raw bits.
KERNEL void X(magnitudes)(wv_rans *rans, uint16_t *magnitude, uint16_t *clipped,
                          uint8_t *state, int *peak, const uint8_t *symbol,
                          const uint8_t *context, int n) {
  const H one = h_set8(1);
  V most = v_zero();
  for (int i = 0; i < n; i += 16) {
    const H in = h_gt8(h_set8(n - i < 16 ? n - i : 16), COLUMNS8);
    const H s = h_and(h_load(symbol + i), in), before = h_load(state + i);
    const H c = h_and(h_load(context + i), h_set8(63));
    const H odd = h_and(before, one);
    const H over = h_sat_sub_u8(c, h_set8(WV_RAW_FROM_CONTEXT));
    const H count = h_and(h_and(h_shr16(over, 2), h_set8(7)), in);
    const int more = h_any(count);
    V half = v_wide_u8(s), v;
    H parity = s;
    if (h_any(h_eq8(s, h_set8(OPEN_SYMBOL))) || (more && !HAS_ALL)) {
      read_magnitudes_plain(rans, magnitude + i, clipped + i, state + i, peak,
                            symbol + i, context + i, n - i < 16 ? n - i : 16);
      continue;
    }
#if HAS_ALL
    if (more) {
      const V p = v_wide_u8(h_look(h_load(powers), count));
      const V under = v_sub16(p, v_set16(1));
      half = v_or(v_mul16(half, p), v_and(X(raw)(rans, count), under));
      parity = h_pack_u16(v_and(half, v_set16(1)));
    }
#endif
    v = v_sub16(v_add16(half, half),
                v_andnot(v_eq16(half, v_zero()), v_wide_u8(odd)));
    v_store(magnitude + i, v);
    v_store(clipped + i, v); // WV_CONTEXT_CLIP needs an open symbol
    most = v_max_s16(most, v);
    h_store(state + i,
            h_xor(h_xor(h_and(h_shr16(before, 1), h_set8(127)),
                        h_and(h_sub8(h_zero(), odd), h_set8(WV_TRELLIS_ODD))),
                  h_and(h_shl16(parity, 2), h_set8(WV_TRELLIS_PARITY))));
  }
  n = v_most16(most);
  *peak = n > *peak ? n : *peak;
}

// signs

#if HAS_ALL
// The weighted sums of 32 columns. The product of bytes takes weights from 0
// on, so the ones under 0 go apart and their sum is taken off.
HELPER void X(sum_signs)(V sum[2], const wv_sign_inputs *h, int i) {
  V down[2] = {v_zero(), v_zero()};
  int j = 0;
  sum[0] = sum[1] = v_zero();
  for (; j < h->positive; j += 2)
    v_madd8(sum, v_load(h->row[j] + i), v_load(h->row[j + 1] + i), h->weight[j],
            h->weight[j + 1]);
  for (; j < h->count; j += 2)
    v_madd8(down, v_load(h->row[j] + i), v_load(h->row[j + 1] + i),
            -h->weight[j], -h->weight[j + 1]);
  sum[0] = v_sub16(sum[0], down[0]);
  sum[1] = v_sub16(sum[1], down[1]);
  v_undo(sum);
}

// wv_sign_strength() of 16 columns
HELPER V X(strengths)(V sum, V level, H context, const wv_level_tables *t) {
  const H lo = h_look64(t->inverse[0], context);
  const H hi = h_look64(t->inverse[1], context);
  const V inverse = v_join(h_zip_lo8(lo, hi), h_zip_hi8(lo, hi));
  const V x = v_shl16(v_min_u16(level, v_set16(64)), 9);
  V v = v_abs16(sum);
  v = v_sat_add_u16(v, v);
  v = v_mulh_u16(v_sat_add_u16(v, v), v_mulh_u16(x, inverse));
  return v_min_u16(v, v_set16(31));
}

KERNEL int X(guess_signs)(uint16_t *chance, uint8_t *flip, uint8_t *mask,
                          const uint16_t *magnitude, const uint8_t *context,
                          const wv_sign_inputs *inputs, int n,
                          const wv_level_tables *t) {
  int count = 0;
  V sum[2]; // of 32 columns, so it has to live for two turns of the loop
  for (int i = 0; i < n; i += 16) {
    if (i % 32 == 0)
      X(sum_signs)(sum, inputs, i);
    const V v = sum[i / 16 % 2], level = v_load(magnitude + i);
    const H c = h_and(h_load(context + i), h_set8(63));
    const unsigned m = ~v_mask16(v_eq16(level, v_zero()));
    // the guess goes along in bit 6
    const H all = h_pack_u16(v_or(X(strengths)(v, level, c, t),
                                  v_and(v_sar16(v, 15), v_set16(64))));
    for (int k = 0; k < 2; ++k) {
      // the columns of this eight that have a sign, side by side
      const unsigned some = i + 8 * k < n ? m >> 8 * k & 255 : 0;
      const H eight = k ? h_zip_hi64(all, all) : all;
      const H packed = h_look(eight, h_load8(t->pack[some]));
      const H row = h_and(packed, h_set8(31));
      h_store(chance + count, h_zip_lo8(h_look32(t->right[0], row),
                                        h_look32(t->right[1], row)));
      h_store8(flip + count, h_gt8(packed, h_set8(63)));
      mask[i / 8 + k] = (uint8_t)some;
      count += t->ones[some];
    }
  }
  return count;
}

KERNEL void X(apply_signs)(int32_t *levels, uint16_t *const magnitude[2],
                           int8_t *signLevels, const uint8_t *symbol,
                           const uint8_t *flip, const uint8_t *mask, int odd,
                           int cols, const wv_level_tables *t) {
  const uint16_t *even = magnitude[0]; // with its signs, when odd is 1
  const V clip = v_set16(WV_SIGN_CLIP), under = v_set16(-WV_SIGN_CLIP);
  const int n = (cols + !odd) / 2;
  for (int i = 0; i < n; i += 16) {
    H minus[2];
    for (int k = 0; k < 2; ++k) {
      const unsigned some = i + 8 * k < n ? mask[i / 8 + k] : 0;
      minus[k] = h_look(h_xor(h_load8(symbol), h_load8(flip)),
                        h_load8(t->spread[some]));
      symbol += t->ones[some];
      flip += t->ones[some];
    }
    const V s = v_wide_s8(h_zip_lo64(minus[0], minus[1]));
    const V v = v_sub16(v_xor(v_load(magnitude[odd] + i), s), s);
    h_store(signLevels + i, h_pack_s16(v_max_s16(v_min_s16(v, clip), under)));
    if (!odd) {
      v_store(magnitude[0] + i, v);
      continue;
    }
    const V e = v_load(even + i), x = v_zip_lo16(e, v), y = v_zip_hi16(e, v);
    int32_t row[32], *to = n - i < 16 ? row : levels + 2 * i;
    v_store(to, v_wide_s16(v_low(x)));
    v_store(to + 8, v_wide_s16(v_low(y)));
    v_store(to + 16, v_wide_s16(v_high(x)));
    v_store(to + 24, v_wide_s16(v_high(y)));
    if (n - i < 16)
      memcpy(levels + 2 * i, row, (size_t)(cols - 2 * i) * 4);
  }
  if (odd && cols > 2 * ((n + 15) & ~15))
    levels[cols - 1] = (int16_t)even[cols / 2];
}

static const wv_level_kernels X(path) = {
    X(contexts),   X(symbols),     X(binary),
    X(magnitudes), X(guess_signs), X(apply_signs)};
#else
// The signs need the look in a table that SSE2 does not have.
static const wv_level_kernels X(path) = {
    X(contexts),   X(symbols),        X(binary),
    X(magnitudes), guess_signs_plain, apply_signs_plain};
#endif

#undef COLUMNS16
#undef COLUMNS8
