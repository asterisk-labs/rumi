// The weights of a context. The reader and the search of the encoder add up the
// neighbours of a level in their own ways, one row by row and the other column
// by column, but both take the weights from here.
//
// wvt_weight has a row for the low band and one for every orientation and depth
// of the other subbands. These are its columns, in units of 2^-20.
//    0        a constant
//    1        times the mean size that the scale code of the subband stands for
//    2 to  4  the parent, its four neighbours, and the two of those that are
//             closest to this level
//    5 to  8  the component before, at the same point, left and right, above
//             and below, and in the corners
//    9 to 10  the component before that one, at the same point and around it
//   11 to 13  the subband before of this depth, at the same point, left and
//             right, above and below
//   14 to 16  the subband before that one, the same
//   17 to 20  this subband for the even columns, one row up, left and right of
//             that, two rows up, and one row up but two columns away
//   21        the share of all the others that the odd columns keep
//   22 to 23  as 0 and 1, added for the odd columns
//   24 to 28  as 17 to 20 for the odd columns, and the even columns beside them

#ifndef GEOZL_WAVELET_DECODE_CONTEXT_WEIGHTS_H
#define GEOZL_WAVELET_DECODE_CONTEXT_WEIGHTS_H

#include "helpers.h"
#include "tables.h"

// The row of wvt_weight for subband s. Depth 2 and the coarser ones share one.
static inline int wv_weight_row(int s, int depths) {
  const int depth = depths - (s + 2) / 3;
  return s == 0 ? 0 : 1 + (s - 1) % 3 * 3 + wv_min(depth, 2);
}

// weight times 2^(codes / 2), which goes from 20 fractional bits to 14. 46341
// is the square root of 2 in 2^-15. The limit keeps the sums of a context in 32
// bits.
static inline uint32_t wv_scale_weight(uint32_t weight, int codes) {
  const uint64_t v = (uint64_t)weight * (codes & 1 ? 46341 : 32768);
  const int shift = 21 - (codes >> 1);
  const uint64_t scaled =
      shift > 0 ? (v + (UINT64_C(1) << (shift - 1))) >> shift : v << -shift;
  return scaled < 4000000 ? (uint32_t)scaled : 4000000;
}

// Weights of n levels of a subband with scale code from, seen by one with scale
// code to. They are zero when the other subband is empty.
static inline void wv_neighbour_weights(uint32_t *out, const uint32_t *row,
                                        int n, int to, int from) {
  for (int i = 0; i < n; ++i)
    out[i] = from ? wv_min_u32(wv_scale_weight(row[i], to - from), 65535) : 0;
}

// Weights of the levels of the same subband, for the even and the odd columns
static inline void wv_own_weights(uint32_t out[2][5], const uint32_t *row) {
  for (int i = 0; i < 5; ++i) {
    out[0][i] = i < 4 ? wv_min_u32((row[17 + i] + 32) >> 6, 65535) : 0;
    out[1][i] = wv_min_u32((row[24 + i] + 32) >> 6, 65535);
  }
}

// What the odd columns keep of the other subbands, 2^-10
static inline uint32_t wv_odd_gain(const uint32_t *row) {
  return wv_min_u32((row[21] + 512) >> 10, 1023);
}

#endif // GEOZL_WAVELET_DECODE_CONTEXT_WEIGHTS_H
