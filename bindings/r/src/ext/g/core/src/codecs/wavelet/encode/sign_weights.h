// Weights of its own for the sign guesses of a subband. levels.c shows a fit
// some signs and the levels around them, and gets weights that make the guesses
// better when those are worth their bits.

#ifndef GEOZL_WAVELET_ENCODE_SIGN_WEIGHTS_H
#define GEOZL_WAVELET_ENCODE_SIGN_WEIGHTS_H

#include "codecs/wavelet/decode/levels.h"

// The samples of a subband in a strip, so it has no more signs there
#define WVE_MAX_SIGNS (WV_STRIP_COLS / 2 * (WV_MAX_TILE_SIDE / 2))

typedef struct {
  // What every weight multiplies in a sample. The 16 more keep the rows from
  // falling on the same lines of the cache.
  float input[WVT_SIGN_TAPS][WVE_MAX_SIGNS + 16];
  float sign[WVE_MAX_SIGNS];    // 1 or -1
  int count;                    // of samples
  int tap[WVT_SIGN_TAPS], taps; // the weights whose component has levels
  int8_t usual[WVT_SIGN_TAPS];  // the weights of wvt_sign
} wve_sign_fit;

void wve_sign_fit_start(wve_sign_fit *fit, const wv_sign_planes *planes);

// Adds a sample. row has the levels that every weight multiplies, from the
// first column on, or NULL where there are none, and i is the column. worth is
// the one of levels.c.
void wve_sign_fit_add(wve_sign_fit *fit, const int8_t *const *row, int i,
                      uint32_t worth, int negative);

// Sets all the weights of the subband. Returns whether they save more bits than
// they take.
int wve_sign_fit_solve(const wve_sign_fit *fit, int8_t weights[WVT_SIGN_TAPS]);

// A weight goes out as its difference to the usual one, with 0, -1, 1, -2 and 2
// as 0, 1, 2, 3 and 4
static inline uint32_t wve_zigzag(int v) {
  return v < 0 ? 2 * (uint32_t)-v - 1 : 2 * (uint32_t)v;
}

#endif // GEOZL_WAVELET_ENCODE_SIGN_WEIGHTS_H
