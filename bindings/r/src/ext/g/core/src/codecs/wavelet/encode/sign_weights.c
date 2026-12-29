// Both sides guess the sign of a level with a weighted sum of the levels around
// it, and only whether the guess is right gets coded. The weights of wvt_sign
// are good for most images. A large subband may do better with weights of its
// own, which then go before its levels.
//
// This is a logistic regression. When z is the sum for a sign, the sign is
// positive with a chance of 1 / (1 + e^-z), and it takes -log2 of the chance of
// what it really is in bits. The bits of all the samples have one lowest point,
// and Newton steps from the usual weights go there. Every weight is also held
// near the usual one, because few samples say little and a large difference
// takes many bits.
//
// A weight is a whole number. It multiplies the level of a neighbour and the
// worth of a guess at this level, and 65536 of that are 1 in z.

#include "sign_weights.h"
#include "algebra.h"

#include <math.h>
#include <string.h>

#define NEWTON_STEPS 5
#define LEAST_SAMPLES 64   // with fewer there is nothing to learn
#define LARGEST_WEIGHT 127 // in the format
#define SPREAD 30.         // how far a weight is expected from the usual one
#define BLOCK 512          // samples at a time

void wve_sign_fit_start(wve_sign_fit *fit, const wv_sign_planes *planes) {
  fit->taps = fit->count = 0;
  for (int i = 0; i < WVT_SIGN_TAPS; ++i)
    if (wv_has_sign_input(planes, i))
      fit->tap[fit->taps++] = i;
  memcpy(fit->usual, planes->weight, WVT_SIGN_TAPS);
}

void wve_sign_fit_add(wve_sign_fit *fit, const int8_t *const *row, int i,
                      uint32_t worth, int negative) {
  const float scale = (float)worth / 65536.f;
  for (int j = 0; j < fit->taps; ++j) {
    const int8_t *level = row[fit->tap[j]];
    fit->input[j][fit->count] = level ? (float)level[i] * scale : 0.f;
  }
  fit->sign[fit->count++] = negative ? -1.f : 1.f;
}

// Adds the bits of n samples to bits. With p for the chance of the sign that a
// sample has, miss gets 1 - p with that sign and curve gets p (1 - p).
static void look_at_block(double *bits, float miss[BLOCK], float curve[BLOCK],
                          const wve_sign_fit *fit, const double *weight,
                          int from, int n) {
  const float *sign = fit->sign + from;
  float z[BLOCK] = {0};
  for (int j = 0; j < fit->taps; ++j) {
    const float w = (float)weight[j], *input = fit->input[j] + from;
    for (int i = 0; i < n; ++i)
      z[i] += w * input[i];
  }
  for (int i = 0; i < n; ++i) {
    const float right = z[i] * sign[i];
    const float p = 1.f / (1.f + expf(right > 30    ? -30
                                      : right < -30 ? 30
                                                    : -right));
    *bits -= log2((double)p);
    miss[i] = sign[i] * (1 - p);
    curve[i] = p * (1 - p);
  }
}

static double bits_of_signs(const wve_sign_fit *fit, const double *weight) {
  float miss[BLOCK], curve[BLOCK];
  double bits = 0;
  for (int from = 0; from < fit->count; from += BLOCK)
    look_at_block(&bits, miss, curve, fit, weight, from,
                  wv_min(BLOCK, fit->count - from));
  return bits;
}

// The sum of a x, in eight parts for the vectors
static double dot(const float *restrict a, const float *restrict x, int n) {
  float sum[8] = {0};
  int i = 0;
  for (; i + 8 <= n; i += 8)
    for (int k = 0; k < 8; ++k)
      sum[k] += a[i + k] * x[i + k];
  for (; i < n; ++i)
    sum[0] += a[i] * x[i];
  return (double)(sum[0] + sum[1] + sum[2] + sum[3] + sum[4] + sum[5] + sum[6] +
                  sum[7]);
}

// The first and second derivatives of the bits, in units of e and with their
// sign turned over. Only the half of curvature under its diagonal is set.
static void find_slopes(double *slope, double *curvature,
                        const wve_sign_fit *fit, const double *weight) {
  const int taps = fit->taps;
  double bits = 0;
  memset(slope, 0, (size_t)taps * sizeof(*slope));
  memset(curvature, 0, (size_t)(taps * taps) * sizeof(*curvature));
  for (int from = 0; from < fit->count; from += BLOCK) {
    const int n = wv_min(BLOCK, fit->count - from);
    float miss[BLOCK], curve[BLOCK], curved[BLOCK];
    look_at_block(&bits, miss, curve, fit, weight, from, n);
    for (int j = 0; j < taps; ++j) {
      const float *input = fit->input[j] + from;
      float sum = 0;
      for (int i = 0; i < n; ++i)
        sum += miss[i] * input[i];
      slope[j] += sum;
      for (int i = 0; i < n; ++i)
        curved[i] = curve[i] * input[i];
      for (int k = 0; k <= j; ++k)
        curvature[j * taps + k] += dot(curved, fit->input[k] + from, n);
    }
  }
}

// One Newton step. Returns 0 when the samples do not say where to go.
static int step_weights(double *weight, const wve_sign_fit *fit) {
  const int taps = fit->taps;
  double slope[WVT_SIGN_TAPS], curvature[WVT_SIGN_TAPS * WVT_SIGN_TAPS];
  find_slopes(slope, curvature, fit, weight);
  for (int j = 0; j < taps; ++j) {
    const double away = weight[j] - fit->usual[fit->tap[j]];
    slope[j] -= away / (SPREAD * SPREAD);
    curvature[j * taps + j] += 1 / (SPREAD * SPREAD) + 1e-9;
  }
  if (!wve_solve(curvature, slope, taps, 1))
    return 0;
  for (int j = 0; j < taps; ++j)
    weight[j] =
        fmin(fmax(weight[j] + slope[j], -LARGEST_WEIGHT), LARGEST_WEIGHT);
  return 1;
}

// What put_sign_weights() of levels.c writes for a difference
static int bits_of_difference(int d) {
  const uint32_t high = (wve_zigzag(d) >> WV_SIGN_FINE_BITS) + 1;
  return 2 * wv_high_bit(high) + 1 + WV_SIGN_FINE_BITS;
}

int wve_sign_fit_solve(const wve_sign_fit *fit, int8_t weights[WVT_SIGN_TAPS]) {
  double weight[WVT_SIGN_TAPS], before;
  int bits = 0;
  if (fit->count < LEAST_SAMPLES)
    return 0;
  for (int j = 0; j < fit->taps; ++j)
    weight[j] = fit->usual[fit->tap[j]];
  before = bits_of_signs(fit, weight);
  for (int i = 0; i < NEWTON_STEPS; ++i)
    if (!step_weights(weight, fit))
      return 0;
  memcpy(weights, fit->usual, WVT_SIGN_TAPS);
  for (int j = 0; j < fit->taps; ++j) {
    const int i = fit->tap[j];
    weight[j] = nearbyint(weight[j]);
    weights[i] = (int8_t)weight[j];
    bits += bits_of_difference(weights[i] - fit->usual[i]);
  }
  return before - bits_of_signs(fit, weight) > bits;
}
