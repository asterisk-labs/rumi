// What a level is expected to be. The context of a level is a weighted sum of
// the magnitudes around it that are already read, in its own subband, in the
// one a depth further, in the other subbands of its depth and in the components
// before. The guess of its sign is a sum of the same kind.
//
// levels.c calls this to read and encode/levels.c to write. Both have to get
// the same numbers, so there is only one copy of it.

#include "context_weights.h"
#include "levels.h"

#include <string.h>

const uint16_t wv_zeros[2 * WV_ROW_ROOM];

void wv_build_mask_tables(wv_level_tables *tables) {
  for (int mask = 0; mask < 256; ++mask) {
    int ones = 0;
    for (int i = 0; i < 8; ++i) {
      const int on = mask >> i & 1;
      tables->pack[mask][i] = 0;
      if (on)
        tables->pack[mask][ones] = (uint8_t)i;
      tables->spread[mask][i] = (uint8_t)(on ? ones : 255);
      tables->words[mask][2 * i] = (uint8_t)(on ? 2 * ones : 255);
      tables->words[mask][2 * i + 1] = (uint8_t)(on ? 2 * ones + 1 : 255);
      ones += on;
    }
    tables->ones[mask] = (uint8_t)ones;
  }
  for (int i = 0; i < 64; ++i)
    for (int k = 0; k < 2; ++k)
      tables->inverse[k][i] = (uint8_t)(wvt_inverse[i] >> 8 * k);
  for (int i = 0; i < 32; ++i)
    for (int k = 0; k < 2; ++k)
      tables->right[k][i] = (uint8_t)(wvt_right[i] >> 8 * k);
}

// the strip and its memory

size_t wv_set_subbands(wv_subband *subband, const wv_tile *tile, int x) {
  const int width = wv_min(tile->paddedCols - x, WV_STRIP_COLS);
  size_t plane = WV_ROW_GAP, level = 0;
  for (int s = 0; s < 1 + 3 * tile->depths; ++s) {
    // the low band is as small as the subbands of the largest depth
    const int halvings = s ? tile->depths - (s - 1) / 3 : tile->depths;
    subband[s].rows = tile->paddedRows >> halvings;
    subband[s].cols = width >> halvings;
    // four columns more than half a row, up to a multiple of the gap
    subband[s].halfStride =
        ((size_t)(subband[s].cols + 1) / 2 + 4 + WV_ROW_GAP - 1) / WV_ROW_GAP *
        WV_ROW_GAP;
    subband[s].planeStart = plane;
    subband[s].levelStart = level + (size_t)(x >> halvings);
    subband[s].levelStride = (size_t)(tile->paddedCols >> halvings);
    plane += 2 * (size_t)subband[s].rows * subband[s].halfStride + WV_ROW_GAP;
    level += (size_t)tile->components * (size_t)subband[s].rows *
             subband[s].levelStride;
  }
  return plane;
}

size_t wv_set_levels_scratch(wv_levels_scratch *scratch, uint8_t *base,
                             size_t plane) {
  wv_arena arena = {base, 0};
  for (int i = 0; i < 3; ++i)
    scratch->clipped[i] = wv_arena_take(&arena, 2 * plane);
  for (int i = 0; i <= WV_SIGN_COMPONENTS; ++i)
    scratch->signLevels[i] = wv_arena_take(&arena, plane);
  const size_t rows = arena.used;
  for (int i = 0; i < 3; ++i)
    scratch->parentRows[i] = wv_arena_row(&arena, 2);
  scratch->parentSum = wv_arena_row(&arena, 4);
  scratch->octetSums = wv_arena_row(&arena, 4);
  scratch->symbols = wv_arena_row(&arena, 1);
  scratch->lowContexts = wv_arena_row(&arena, 1);
  scratch->packed = wv_arena_take(&arena, 2 * WV_ROW_ROOM);
  scratch->coded = wv_arena_row(&arena, 1);
  scratch->guesses = wv_arena_row(&arena, 1);
  scratch->nonZero = wv_arena_row(&arena, 1);
  scratch->chance = wv_arena_row(&arena, 2);
  for (int odd = 0; odd < 2; ++odd) {
    scratch->states[odd] = wv_arena_row(&arena, 1);
    scratch->contexts[odd] = wv_arena_row(&arena, 1);
    scratch->magnitude[odd] = wv_arena_row(&arena, 2);
  }
  // The vectors read past the end of a row, so all of it needs a value.
  if (base != NULL)
    memset(base + rows, 0, arena.used - rows);
  scratch->ownTables = wv_arena_take(&arena, sizeof(wv_level_tables));
  return arena.used;
}

void wv_clear_edges(wv_levels_job *job) {
  const wv_levels_scratch *scratch = &job->scratch;
  for (int s = 0; s < 1 + 3 * job->tile->depths; ++s) {
    const size_t gap = job->subband[s].planeStart - WV_ROW_GAP;
    for (int i = 0; i < 3; ++i)
      memset(scratch->clipped[i] + gap, 0, 2 * WV_ROW_GAP);
    for (int i = 0; i <= WV_SIGN_COMPONENTS && scratch->signLevels[i]; ++i)
      memset(scratch->signLevels[i] + gap, 0, WV_ROW_GAP);
  }
}

// the weights of a subband

static int are_small(const uint32_t *weight, int n) {
  uint32_t all = 0;
  for (int i = 0; i < n; ++i)
    all |= weight[i];
  return all < 32768;
}

void wv_set_context_weights(wv_context_weights *weights,
                            const uint8_t (*scale)[WV_MAX_SUBBANDS], int depths,
                            int c, int s) {
  const uint32_t *row = wvt_weight[wv_weight_row(s, depths)];
  const int siblings = s ? (s - 1) % 3 : 0; // read before it in its depth
  const int own = scale[c][s];
  weights->bias = 1 + wv_scale_weight(row[0], 0) +
                  wv_scale_weight(row[1], own - WV_SCALE_UNIT);
  wv_neighbour_weights(weights->parent, row + 2, 3, own,
                       s > 3 ? scale[c][s - 3] : 0);
  wv_neighbour_weights(weights->before, row + 5, 4, own,
                       c > 0 ? scale[c - 1][s] : 0);
  wv_neighbour_weights(weights->before2, row + 9, 2, own,
                       c > 1 ? scale[c - 2][s] : 0);
  wv_neighbour_weights(weights->sibling, row + 11, 3, own,
                       siblings > 0 ? scale[c][s - 1] : 0);
  wv_neighbour_weights(weights->sibling2, row + 14, 3, own,
                       siblings > 1 ? scale[c][s - 2] : 0);
  wv_own_weights(weights->own, row);
  // The odd columns already know the ones at both sides, so the others count
  // less for them.
  weights->gain[0] = 1024;
  weights->gain[1] = wv_odd_gain(row);
  weights->offset[0] = 0;
  weights->offset[1] = wv_scale_weight(row[22], 0) +
                       wv_scale_weight(row[23], own - WV_SCALE_UNIT);
  weights->small =
      are_small(weights->parent, 3) && are_small(weights->before, 4) &&
      are_small(weights->before2, 2) && are_small(weights->sibling, 3) &&
      are_small(weights->sibling2, 3) && are_small(weights->own[0], 5) &&
      are_small(weights->own[1], 5);
}

// the rows around a row

wv_context_planes wv_find_context_planes(const wv_levels_job *job, int c,
                                         int s) {
  uint16_t *const *clipped = job->scratch.clipped;
  const wv_subband *subband = &job->subband[s];
  const int siblings = s ? (s - 1) % 3 : 0; // read before it in its depth
  wv_context_planes planes = {
      clipped[c % 3] + subband->planeStart, NULL, NULL, NULL, NULL, NULL};
  if (s > 3 && job->scale[c][s - 3])
    planes.parent = clipped[c % 3] + subband[-3].planeStart;
  if (c > 0 && job->scale[c - 1][s])
    planes.before = clipped[(c - 1) % 3] + subband->planeStart;
  if (c > 1 && job->scale[c - 2][s])
    planes.before2 = clipped[(c - 2) % 3] + subband->planeStart;
  if (siblings > 0 && job->scale[c][s - 1])
    planes.sibling = clipped[c % 3] + subband[-1].planeStart;
  if (siblings > 1 && job->scale[c][s - 2])
    planes.sibling2 = clipped[c % 3] + subband[-2].planeStart;
  return planes;
}

// Row y of the parent with its halves put together, zeros past the last one
static void join_parent(uint16_t *to, const uint16_t *plane,
                        const wv_subband *subband, int y) {
  const uint16_t *even = y < subband->rows
                             ? plane + 2 * (size_t)y * subband->halfStride
                             : wv_zeros;
  const uint16_t *odd = even + subband->halfStride;
  for (int i = 0; i < subband->cols / 2; ++i) {
    to[2 * i] = even[i];
    to[2 * i + 1] = odd[i];
  }
  if (subband->cols & 1)
    to[subband->cols - 1] = even[subband->cols / 2];
  to[-1] = to[subband->cols] = 0;
}

// What the bias and the first two weights of the parent add up to. Rows 2 y and
// 2 y + 1 share it, and in them columns 2 x and 2 x + 1.
static void sum_parent(uint32_t *to, const wv_context_weights *weights,
                       uint16_t *const *rows, int cols) {
  const uint16_t *above = rows[0], *row = rows[1], *below = rows[2];
  for (int x = 0; x < cols; ++x)
    to[x] = weights->bias + weights->parent[0] * row[x] +
            weights->parent[1] *
                ((uint32_t)row[x - 1] + row[x + 1] + above[x] + below[x]);
}

void wv_next_parent(wv_levels_job *job, const wv_context_weights *weights,
                    const wv_context_planes *planes, int s, int y) {
  uint16_t **rows = job->scratch.parentRows, *oldest = rows[0];
  const wv_subband *parent = &job->subband[s - 3];
  if (y == 0) {
    memset(rows[1] - 1, 0, ((size_t)parent->cols + 2) * 2);
    join_parent(rows[2], planes->parent, parent, 0);
  }
  rows[0] = rows[1];
  rows[1] = rows[2];
  rows[2] = oldest;
  join_parent(oldest, planes->parent, parent, y / 2 + 1);
  sum_parent(job->scratch.parentSum, weights, rows, parent->cols);
}

// Rows y, y - 1 and y + 1 of a plane
static void find_rows(const uint16_t **to, const uint16_t *plane,
                      const wv_subband *subband, int y) {
  const size_t row = 2 * subband->halfStride;
  const uint16_t *none = wv_zeros + WV_ROW_GAP;
  to[0] = plane ? plane + (size_t)y * row : none;
  to[1] = plane && y > 0 ? to[0] - row : none;
  to[2] = plane && y + 1 < subband->rows ? to[0] + row : none;
}

void wv_set_neighbours(wv_neighbours *around, const wv_levels_job *job,
                       const wv_context_planes *planes, int s, int y) {
  const wv_subband *subband = &job->subband[s];
  uint16_t *const *rows = job->scratch.parentRows;
  const size_t row = 2 * subband->halfStride;
  const uint16_t *none = wv_zeros + WV_ROW_GAP;
  around->halfStride = (ptrdiff_t)subband->halfStride;
  around->parentSum = job->scratch.parentSum;
  // an even row is closer to the row above its parent, an odd one to the next
  around->parentNear = planes->parent ? rows[y & 1 ? 2 : 0] : none;
  around->parentBeside = planes->parent ? rows[1] - 1 : none;
  find_rows(around->before, planes->before, subband, y);
  find_rows(around->before2, planes->before2, subband, y);
  find_rows(around->sibling, planes->sibling, subband, y);
  find_rows(around->sibling2, planes->sibling2, subband, y);
  around->self = planes->self + (size_t)y * row;
  around->above = y > 0 ? around->self - row : none;
  around->above2 = y > 1 ? around->above - row : none;
}

// the contexts

// The sums do not wrap in 32 bits. Magnitudes have 10 bits and the weights of
// other subbands have 16, and what those add stops at 22 bits before the own
// ones come.
void wv_contexts_plain(uint8_t *context, uint32_t *sums, const uint8_t *state,
                       const wv_context_weights *w, const wv_neighbours *r,
                       int odd, int n) {
  const uint32_t *own = w->own[odd];
  for (int i = 0; i < n; ++i) {
    const ptrdiff_t at = wv_same_column(r, odd) + i;
    const ptrdiff_t left = wv_left_column(r, odd) + i;
#define AT(row) ((uint32_t)(row)[at])
#define BESIDE(row) ((uint32_t)(row)[left] + (row)[left + 1])
    const uint32_t parent =
        r->parentSum[i] + w->parent[2] * ((uint32_t)r->parentNear[i] +
                                          r->parentBeside[i + 2 * odd]);
    const uint32_t before =
        w->before[0] * AT(r->before[0]) + w->before[1] * BESIDE(r->before[0]) +
        w->before[2] * (AT(r->before[1]) + AT(r->before[2])) +
        w->before[3] * (BESIDE(r->before[1]) + BESIDE(r->before[2]));
    const uint32_t before2 =
        w->before2[0] * AT(r->before2[0]) +
        w->before2[1] *
            (BESIDE(r->before2[0]) + AT(r->before2[1]) + AT(r->before2[2]));
    const uint32_t sibling =
        w->sibling[0] * AT(r->sibling[0]) +
        w->sibling[1] * BESIDE(r->sibling[0]) +
        w->sibling[2] * (AT(r->sibling[1]) + AT(r->sibling[2]));
    const uint32_t sibling2 =
        w->sibling2[0] * AT(r->sibling2[0]) +
        w->sibling2[1] * BESIDE(r->sibling2[0]) +
        w->sibling2[2] * (AT(r->sibling2[1]) + AT(r->sibling2[2]));
    const uint32_t self =
        own[0] * AT(r->above) + own[1] * BESIDE(r->above) +
        own[2] * AT(r->above2) +
        own[3] * ((uint32_t)r->above[at - 1] + r->above[at + 1]) +
        (odd ? own[4] * BESIDE(r->self) : 0);
#undef AT
#undef BESIDE
    const uint32_t others = wv_min_u32(
        parent + before + before2 + sibling + sibling2, (1u << 22) - 1);
    const uint32_t size = wv_min_u32(
        w->offset[odd] + (others * w->gain[odd] >> 10) + self, (1u << 24) - 1);
    sums[i / WV_OCTET] = (i % WV_OCTET ? sums[i / WV_OCTET] : 0) + size;
    context[i] = (uint8_t)(wv_context_of(size) | (state[i] & 1) << 6);
  }
}

void wv_join_bytes(uint8_t *to, const uint8_t *even, const uint8_t *odd,
                   int n) {
  for (int i = 0; i < n / 2; ++i) {
    to[2 * i] = even[i];
    to[2 * i + 1] = odd[i];
  }
  if (n & 1)
    to[n - 1] = even[n / 2];
}

// the signs

int wv_may_have_sign_weights(const wv_levels_job *job, int c, int s) {
  const uint64_t area =
      (uint64_t)job->subband[s].rows * (uint64_t)job->subband[s].cols;
  // the mean magnitude is about 2^octaves
  const int octaves = (job->scale[c][s] - WV_SCALE_UNIT) >> 1;
  return (octaves < 0 ? area >> -octaves : area << octaves) >= WV_SIGN_WORTH;
}

void wv_find_sign_planes(wv_sign_planes *planes, const wv_levels_job *job,
                         int c, int s) {
  int8_t *const *plane = job->scratch.signLevels;
  const size_t start = job->subband[s].planeStart;
  const int depth = job->tile->depths - (s + 2) / 3;
  for (int i = 0; i < WV_SIGN_COMPONENTS; ++i) {
    const int before = c - 1 - i;
    planes->before[i] = before >= 0 && job->scale[before][s]
                            ? plane[before % (WV_SIGN_COMPONENTS + 1)] + start
                            : NULL;
  }
  planes->self = plane[c % (WV_SIGN_COMPONENTS + 1)] + start;
  memcpy(planes->weight, wvt_sign[wv_min(depth, 3)][(s - 1) % 3],
         WVT_SIGN_TAPS);
}

void wv_set_sign_inputs(wv_sign_inputs *inputs, const wv_sign_planes *planes,
                        const wv_subband *subband, int odd) {
  int count = 0;
  for (int negative = 0; negative < 2; ++negative) {
    for (int i = 0; i < WVT_SIGN_TAPS; ++i) {
      const int weight = planes->weight[i];
      int8_t up;
      const int8_t *row = wv_sign_input(planes, subband, odd, i, &up);
      if (row == NULL || (negative ? weight >= 0 : weight <= 0))
        continue;
      inputs->firstRow[count] = row;
      inputs->rowsUp[count] = up;
      inputs->weight[count++] = (int8_t)weight;
    }
    // The vectors take the inputs in pairs, so the odd one gets a weight of 0.
    if (count & 1) {
      inputs->firstRow[count] = inputs->firstRow[count - 1];
      inputs->rowsUp[count] = inputs->rowsUp[count - 1];
      inputs->weight[count++] = 0;
    }
    if (!negative)
      inputs->positive = count;
  }
  inputs->count = count;
}

void wv_set_sign_rows(wv_sign_inputs *inputs, const wv_subband *subband,
                      int y) {
  const ptrdiff_t at = y * 2 * (ptrdiff_t)subband->halfStride;
  const int8_t *none = (const int8_t *)(wv_zeros + WV_ROW_GAP);
  for (int i = 0; i < inputs->count; ++i) {
    const int up = inputs->rowsUp[i];
    const int there = up < 0 ? y + 1 < subband->rows : y >= up;
    inputs->row[i] = there ? inputs->firstRow[i] + at : none;
  }
}
