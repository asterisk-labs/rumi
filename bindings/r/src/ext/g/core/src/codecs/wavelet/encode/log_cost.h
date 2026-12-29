// What a matrix or a prediction would cost in bits, without coding anything.
//
// The coefficients of a subband are cut in small square cells. In a cell where
// a component has a mean square of e, each of its coefficients takes about
//
//   log2(1 + e / noise) / 2   bits.
//
// It is the cost of a Gaussian of that variance when an error of noise, a
// square too, is allowed. Far under the noise a coefficient is nearly free, and
// far over it four times the energy costs one bit more. The sum over all the
// cells is the log cost.
//
// A component is a row m of a matrix M times the bands, so its mean square in a
// cell is m C m', where C is the covariance of the bands there. The covariances
// are all that this file needs. It can price any matrix without going back to
// the coefficients, and it can turn the covariances instead of the bands.
//
// mix.c looks for the matrix with the lowest log cost and predict.c compares
// predictions by it.

#ifndef GEOZL_WAVELET_ENCODE_LOG_COST_H
#define GEOZL_WAVELET_ENCODE_LOG_COST_H

#include <stddef.h>
#include <stdint.h>

// How many depths the statistics of a tile have
static inline int wve_stats_depths(int paddedRows, int paddedCols) {
  return paddedRows >= 128 && paddedCols >= 128 ? 5 : 4;
}

// The covariance of the bands in every cell, as a row of count values for every
// pair of bands i <= j. The rows are stride floats apart.
typedef struct {
  int bands;
  size_t count, stride;
  float *covariance;
  void *block; // to free, covariance is inside
} wve_cells;

static inline int wve_pairs(int bands) { return bands * (bands + 1) / 2; }

// The row of a pair of bands
static inline int wve_pair(int bands, int i, int j) {
  return i < j ? i * (2 * bands - i - 1) / 2 + j
               : j * (2 * bands - j - 1) / 2 + i;
}

// Memory for some cells, to give back with free(block). covariance is NULL when
// there is none.
wve_cells wve_cells_make(int bands, size_t count);

// The cells from first on, count of them, in the same memory
wve_cells wve_cells_part(const wve_cells *cells, size_t first, size_t count);

// How a subband of rows x cols coefficients is cut. Squares of squareSide
// coefficients have cells of cellSide. All the squares give their first cell,
// then all of them give the second one, and so on.
typedef struct {
  int rows, cols, squareSide, cellSide;
} wve_grid;

// Fills the cells from first on with a subband whose bands are plane floats
// apart. Returns how many they are.
size_t wve_cells_fill(wve_cells *cells, size_t first, const float *subband,
                      size_t plane, const wve_grid *grid);

// The covariances of the components, out = M in M' in every cell
void wve_cells_turn(wve_cells *out, const wve_cells *in, const double *M);

// Place i of n that are spread over count, one in every n-th part of it but not
// always at the same distance
static inline size_t wve_spread(size_t i, size_t n, size_t count) {
  const size_t shake = i * 40503u % 65536 * count / 65536;
  return n >= count ? i : (i * count + shake) / n;
}

// Takes at most so many cells, spread over all of them
void wve_cells_sample(wve_cells *out, const wve_cells *in, size_t most);

// The mean square of some components in every cell, a row of stride floats for
// each. M has a row for each component.
void wve_energies(float *energy, size_t stride, const double *M, int components,
                  const wve_cells *cells);

// The sum of log2(1 + e / noise) over n mean squares
double wve_log_sum(const float *energy, size_t n, double noise);

// The same sum in count places at once, one term after another. The product of
// the terms is held as a mantissa from 1 to 2 and a power of two.
typedef struct {
  size_t count;
  int terms;
  float *mantissa;
  int32_t *exponent;
} wve_logs;
void wve_logs_clear(wve_logs *logs);
void wve_logs_add(wve_logs *logs, const float *energy, double noise);
// out += weight times the sums
void wve_logs_read(float *out, const wve_logs *logs, double weight);

// Turns the rows of M, bands x bands and orthonormal, until the log cost stops
// falling, and the cells with them. The first sweeps, wide of them, try every
// angle for every pair of rows. The next ones, near of them, stay close to
// where the pair is. work has 2 count + 512 floats.
void wve_log_fit(double *M, wve_cells *cells, double noise, int wide, int near,
                 float *work);

// Sorts the rows of M by the energy of their component, the largest first. The
// cells are those that wve_log_fit left and they stay as they are.
void wve_log_order(double *M, const wve_cells *cells);

#endif // GEOZL_WAVELET_ENCODE_LOG_COST_H
