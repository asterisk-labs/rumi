// Turns rotations into a matrix. A tile does not write the entries of its
// matrices but the angles of rotations. They are fewer numbers, and whatever
// they are the rows of the matrix are orthonormal up to the rounding. There are
// no floats here, because two machines may round a sine in two ways.

#include "matrix.h"

#define ONE_BITS 24    // the matrix has this many bits after the point here
#define SERIES_BITS 36 // and the terms of the sine have these
#define MATRIX_BITS 14 // and the matrix has these at the end

// The sine of an angle of 0 to 2^11, in 2^-11 quarter turns, with ONE_BITS
// after the point. These are the first seven terms of its series,
// (pi / 2)^n / n! for the odd n up to 13.
static int64_t find_sine(int angle) {
  static const int64_t term[7] = {
      107944301636, 44390314771, 5476435575, 321727694, 11025434, 247311, 3912};
  const int64_t square = (int64_t)angle * angle;
  const int shift = SERIES_BITS + WV_ANGLE_BITS - ONE_BITS;
  int64_t sum = term[6];
  for (int i = 5; i >= 0; --i)
    sum = term[i] - (sum * square >> 2 * WV_ANGLE_BITS);
  return (sum * angle + ((int64_t)1 << (shift - 1))) >> shift;
}

// A product of two numbers with ONE_BITS, back to ONE_BITS
static int64_t round_product(int64_t v) {
  return (v + ((int64_t)1 << (ONE_BITS - 1))) >> ONE_BITS;
}

// Begins with the identity and turns its columns two at a time. Row k of the
// rotations turns column k with each one after it. The rows go from the last to
// the first.
void wv_build_matrix(int32_t (*matrix)[WV_MAX_BANDS],
                     const wv_rotations *rotations, int bands, int components) {
  const int drop = ONE_BITS - MATRIX_BITS;
  int64_t m[WV_MAX_BANDS][WV_MAX_BANDS] = {{0}};
  for (int i = 0; i < bands; ++i)
    m[i][i] = (int64_t)1 << ONE_BITS;
  for (int k = components - 1; k >= 0; --k)
    for (int j = k + 1; j < bands; ++j) {
      const int32_t turn = rotations->angle[k][j - k - 1];
      const int32_t angle = (turn < 0 ? -turn : turn)
                            << (WV_ANGLE_BITS - rotations->bits[k]);
      const int64_t cosine = find_sine((1 << WV_ANGLE_BITS) - angle);
      const int64_t sine = turn < 0 ? -find_sine(angle) : find_sine(angle);
      for (int i = 0; i < bands && turn != 0; ++i) {
        const int64_t p = m[i][k], q = m[i][j];
        m[i][k] = round_product(p * cosine - q * sine);
        m[i][j] = round_product(p * sine + q * cosine);
      }
    }
  for (int c = 0; c < components; ++c)
    for (int b = 0; b < bands; ++b)
      matrix[c][b] = (int32_t)((m[c][b] + (1 << (drop - 1))) >> drop);
}
