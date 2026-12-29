// The matrices that mix the bands of a tile into components.
//
// The bands show the same ground, so they look alike, and coding each one alone
// pays for the same detail many times. A matrix M with one row for every
// component takes that apart,
//
//   component = M band,
//
// so that a few components hold nearly everything and the others cost little. M
// is orthonormal. The decoder only has to transpose it, and an error in the
// components is as large in the bands. Among those matrices the best one is the
// one with the lowest log cost, see log_cost.h.
//
// Water, fields and clouds need different matrices. The tile has one for all of
// it, mix, and may have up to 8 classes with their own, classMix, which go on
// top of mix. Every cell of 16 x 16 pixels has a class. Here it is called a
// square, because a cell in this file is one of the small ones of log_cost.h.
// Classes only work at depths 0 to 2, where a square still has whole cells of
// coefficients. A class has one matrix for depths 1 and 2 and another one for
// depth 0.
//
// wve_choose_matrices, at the end, goes in this order.
//
// 1. fit_tile_matrix finds the matrix of the tile.
// 2. find_classes puts together the squares whose bands are correlated in the
//    same way. Then it fits a matrix to each class and gives each square the
//    class that is cheapest for it, in turns.
// 3. smooth_class_map gives up some of that so that neighbours have the same
//    class, because the map takes bits too.
// 4. set_tile_matrix and set_class_matrices write the matrices as rotations
//    with few bits, and take back from them the integer matrices of the
//    decoder.
//
// wve_stats_make comes first and once for a variant. It has the covariances of
// the bands in all the cells, which is all that the four steps look at.

#include "algebra.h"
#include "encoder.h"
#include "log_cost.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MATRIX (WV_MAX_BANDS * WV_MAX_BANDS)
#define MOST_PAIRS (WV_MAX_BANDS * (WV_MAX_BANDS - 1) / 2)
#define PI 3.14159265358979323846

#define FIT_CELLS 16384 // most cells that a matrix is fitted to
#define PRICED 1500     // most cells that decide the precision of the angles
#define CHUNK 1024      // squares or coefficients that are priced at a time
#define ENERGIES 2048   // room of a component for CHUNK or PRICED energies

// The cells of a tile stand in this order. A square has 18 of them at depths 0
// to 2, and a slot is the same one of all the squares. The numbers are the
// first slot of every depth.
enum {
  DEPTH2 = 0, // 3 slots, a cell of 2 x 2 in each of HL, LH and HH
  DEPTH1 = 3, // 3 slots, a cell of 4 x 4 in each
  DEPTH0 = 6, // 12 slots, four cells of 4 x 4 in each
  SLOTS = 18  // then cells of 4 x 4, of depth 2 again and of the coarser ones
};

// The slots of the two matrices of a class
static const size_t classSlots[3] = {DEPTH2, DEPTH0, SLOTS};

struct wve_stats {
  int bands, paddedRows, paddedCols, depths;
  size_t squares;
  size_t coarse;            // first cell of the depths without classes
  double principal[MATRIX]; // the principal components of the pixels
  float *coef;              // their 9/7 wavelet
  wve_cells cells;          // and the covariances of that
  double noise;             // what the next fields were made for, 0 for nothing
  double fitted[MATRIX];    // the matrix of the tile, over the principal ones
  wve_cells turned;         // the slots after that matrix
};

// a times b, both bands x bands, or a times the transpose of b
static void multiply(double *out, const double *a, const double *b, int bands,
                     int transposed) {
  double product[MATRIX];
  for (int i = 0; i < bands; ++i)
    for (int j = 0; j < bands; ++j) {
      double sum = 0;
      for (int k = 0; k < bands; ++k)
        sum += a[i * bands + k] *
               (transposed ? b[j * bands + k] : b[k * bands + j]);
      product[i * bands + j] = sum;
    }
  memcpy(out, product, (size_t)(bands * bands) * sizeof(*product));
}

static void set_identity(double *m, int bands) {
  for (int i = 0; i < bands * bands; ++i)
    m[i] = i % (bands + 1) == 0;
}

// statistics

static size_t count_coarse_cells(const wve_stats *stats) {
  size_t count = 0;
  for (int depth = 2; depth < stats->depths; ++depth)
    count += 3 * (size_t)((stats->paddedRows >> (depth + 1)) / 4) *
             (size_t)((stats->paddedCols >> (depth + 1)) / 4);
  return count;
}

// Fills the cells from at on with HL, LH and HH of a depth. Returns where the
// next ones go.
static size_t fill_depth(wve_stats *stats, size_t at, int depth, int squareSide,
                         int cellSide) {
  const wve_grid grid = {stats->paddedRows >> (depth + 1),
                         stats->paddedCols >> (depth + 1), squareSide,
                         cellSide};
  const size_t plane = (size_t)grid.rows * (size_t)grid.cols;
  // all that is coarser stands before and is as large as one of the three
  for (size_t s = 1; s <= 3; ++s)
    at += wve_cells_fill(&stats->cells, at,
                         stats->coef + s * (size_t)stats->bands * plane, plane,
                         &grid);
  return at;
}

// Depth 2 goes twice. Its cells of 2 x 2 fit in a square, and those of 4 x 4
// serve the matrix of the tile like those of the coarser depths.
static void fill_cells(wve_stats *stats) {
  size_t at = fill_depth(stats, 0, 2, 2, 2);
  at = fill_depth(stats, at, 1, 4, 4);
  at = fill_depth(stats, at, 0, 8, 4);
  at = fill_depth(stats, at, 2, 4, 4);
  stats->coarse = at;
  for (int depth = 3; depth < stats->depths; ++depth)
    at = fill_depth(stats, at, depth, 4, 4);
}

int wve_stats_make(wve_stats **out, const float *signal, int bands,
                   int paddedRows, int paddedCols) {
  const size_t area = (size_t)paddedRows * (size_t)paddedCols;
  double covariance[MATRIX], variance[WV_MAX_BANDS];
  float *components;
  wve_stats *stats = calloc(1, sizeof(*stats));
  int e = WV_MEMORY;
  *out = NULL;
  if (stats == NULL)
    return WV_MEMORY;
  stats->bands = bands;
  stats->paddedRows = paddedRows;
  stats->paddedCols = paddedCols;
  stats->depths = wve_stats_depths(paddedRows, paddedCols);
  stats->squares = area / 256;
  stats->cells =
      wve_cells_make(bands, SLOTS * stats->squares + count_coarse_cells(stats));
  stats->turned = wve_cells_make(bands, SLOTS * stats->squares);
  stats->coef = malloc((size_t)bands * area * sizeof(*stats->coef));
  components = malloc((size_t)bands * area * sizeof(*components));
  if (stats->cells.covariance != NULL && stats->turned.covariance != NULL &&
      stats->coef != NULL && components != NULL) {
    wve_gram(covariance, signal, area, bands, area);
    wve_eigen(stats->principal, variance, covariance, bands);
    wve_apply(components, area, stats->principal, bands, bands, signal, area,
              area);
    e = wve_wave97(stats->coef, components, bands, paddedRows, paddedCols,
                   stats->depths);
  }
  free(components);
  if (e != WV_OK) {
    wve_stats_free(stats);
    return e;
  }
  fill_cells(stats);
  *out = stats;
  return WV_OK;
}

void wve_stats_free(wve_stats *stats) {
  if (stats == NULL)
    return;
  free(stats->cells.block);
  free(stats->turned.block);
  free(stats->coef);
  free(stats);
}

// memory of one call

typedef struct {
  wve_cells sample, fit; // some cells, before and after a matrix
  float *fitWork;        // of wve_log_fit
  float *energy;         // ENERGIES for every component
  float *bits;           // of the squares, a row for every class
  float *features;       // of the squares, a row for every pair of components
  uint32_t *list;        // the squares of a class
  uint8_t *map;          // the class of every square
  wve_logs logs;
} workspace;

static void free_workspace(workspace *w) {
  free(w->sample.block);
  free(w->fit.block);
  free(w->fitWork);
  free(w->energy);
  free(w->bits);
  free(w->features);
  free(w->list);
  free(w->map);
  free(w->logs.mantissa);
  free(w->logs.exponent);
}

static int make_workspace(workspace *w, const wve_stats *stats) {
  const size_t cells = wv_min_size(FIT_CELLS, stats->cells.count);
  const size_t squares = stats->squares;
  const size_t pairs = (size_t)wve_pairs(stats->bands);
  memset(w, 0, sizeof(*w));
  w->sample = wve_cells_make(stats->bands, cells);
  w->fit = wve_cells_make(stats->bands, cells);
  w->fitWork = malloc((2 * cells + 512) * sizeof(*w->fitWork));
  w->energy = malloc((size_t)stats->bands * ENERGIES * sizeof(*w->energy));
  w->bits = malloc(WV_MAX_CLASSES * squares * sizeof(*w->bits));
  w->features =
      malloc((pairs + WV_MAX_CLASSES) * squares * sizeof(*w->features));
  w->list = malloc(squares * sizeof(*w->list));
  w->map = calloc(squares, 1);
  w->logs.count = CHUNK;
  w->logs.mantissa = malloc(CHUNK * sizeof(*w->logs.mantissa));
  w->logs.exponent = malloc(CHUNK * sizeof(*w->logs.exponent));
  if (w->sample.covariance && w->fit.covariance && w->fitWork && w->energy &&
      w->bits && w->features && w->list && w->map && w->logs.mantissa &&
      w->logs.exponent)
    return WV_OK;
  free_workspace(w);
  return WV_MEMORY;
}

// the matrix of the tile

// All the cells but those of 2 x 2, whose coefficients come again in others
static wve_cells all_cells(const wve_stats *stats) {
  const size_t first = DEPTH1 * stats->squares;
  return wve_cells_part(&stats->cells, first, stats->cells.count - first);
}

// Fits the matrix of the tile and turns the slots with it, or leaves what an
// earlier call did for the same noise
static void fit_tile_matrix(wve_stats *stats, workspace *w, double noise) {
  const wve_cells all = all_cells(stats);
  const wve_cells slots =
      wve_cells_part(&stats->cells, 0, SLOTS * stats->squares);
  if (stats->noise == noise)
    return;
  wve_cells_sample(&w->fit, &all, FIT_CELLS);
  set_identity(stats->fitted, stats->bands);
  wve_log_fit(stats->fitted, &w->fit, noise, 2, 3, w->fitWork);
  wve_log_order(stats->fitted, &w->fit);
  wve_cells_turn(&stats->turned, &slots, stats->fitted);
  stats->noise = noise;
}

// the first classes, by k-means
//
// Two squares need the same matrix when their components are correlated in the
// same way, however bright they are. So a square is a point whose coordinates
// are the correlations of all the pairs of components, and the classes are
// groups of points that are near each other.

// Adds up the covariances of a pair of components over the cells of 4 x 4 of
// every square
static void sum_cells(float *out, const wve_stats *stats, int i, int j) {
  const float *row =
      stats->turned.covariance +
      (size_t)wve_pair(stats->bands, i, j) * stats->turned.stride;
  for (size_t k = 0; k < stats->squares; ++k) {
    float sum = 0;
    for (size_t slot = DEPTH1; slot < SLOTS; ++slot)
      sum += row[slot * stats->squares + k];
    out[k] = sum;
  }
}

// Sets a row of correlations for every pair and returns how many there are
static int find_correlations(float *out, const wve_stats *stats) {
  const size_t squares = stats->squares;
  const int bands = stats->bands;
  float *scale = out + (size_t)(bands * (bands - 1) / 2) * squares;
  int pairs = 0;
  for (int i = 0; i < bands; ++i)
    sum_cells(scale + (size_t)i * squares, stats, i, i);
  for (size_t k = 0; k < (size_t)bands * squares; ++k)
    scale[k] = 1 / sqrtf((scale[k] > 0 ? scale[k] : 0) + (float)stats->noise);
  for (int i = 0; i < bands; ++i)
    for (int j = i + 1; j < bands; ++j, ++pairs) {
      const float *u = scale + (size_t)i * squares;
      const float *v = scale + (size_t)j * squares;
      float *row = out + (size_t)pairs * squares;
      sum_cells(row, stats, i, j);
      for (size_t k = 0; k < squares; ++k)
        row[k] *= u[k] * v[k];
    }
  return pairs;
}

static void add_squares(float *restrict sum, const float *restrict x,
                        float center, size_t n) {
  for (size_t i = 0; i < n; ++i)
    sum[i] += (x[i] - center) * (x[i] - center);
}

// The squared distance of every point to a center
static void find_distances(float *distance, const float *features, size_t n,
                           int pairs, const float *center) {
  memset(distance, 0, n * sizeof(*distance));
  for (int p = 0; p < pairs; ++p)
    add_squares(distance, features + (size_t)p * n, center[p], n);
}

// Fixed numbers that look random, so that a tile always gives the same frame
static uint32_t next_random(uint32_t *state) {
  uint32_t x = *state += 0x9e3779b9u;
  x = (x ^ x >> 16) * 0x85ebca6bu;
  x = (x ^ x >> 13) * 0xc2b2ae35u;
  return x ^ x >> 16;
}

static void copy_point(float *center, const float *features, size_t n,
                       int pairs, size_t square) {
  for (int p = 0; p < pairs; ++p)
    center[p] = features[(size_t)p * n + square];
}

// The first centers are points far from each other. The odds of a point grow
// with its squared distance to the nearest center so far.
static void pick_centers(float (*center)[MOST_PAIRS], const float *features,
                         size_t n, int pairs, int count, float *nearest,
                         float *distance, uint32_t *seed) {
  copy_point(center[0], features, n, pairs, next_random(seed) % n);
  find_distances(nearest, features, n, pairs, center[0]);
  for (int k = 1; k < count; ++k) {
    double sum = 0, at;
    size_t point = 0;
    for (size_t i = 0; i < n; ++i)
      sum += nearest[i] + 1e-12;
    at = next_random(seed) / 4294967296.0 * sum;
    for (; point + 1 < n && at >= nearest[point] + 1e-12; ++point)
      at -= nearest[point] + 1e-12;
    copy_point(center[k], features, n, pairs, point);
    find_distances(distance, features, n, pairs, center[k]);
    for (size_t i = 0; i < n; ++i)
      nearest[i] = distance[i] < nearest[i] ? distance[i] : nearest[i];
  }
}

// Gives every square the class with the lowest cost. Returns how many change.
static size_t take_cheapest(uint8_t *map, const float *cost, size_t n,
                            int count) {
  size_t changed = 0;
  for (size_t i = 0; i < n; ++i) {
    int best = 0;
    for (int k = 1; k < count; ++k)
      best = cost[(size_t)k * n + i] < cost[(size_t)best * n + i] ? k : best;
    changed += map[i] != best;
    map[i] = (uint8_t)best;
  }
  return changed;
}

// Moves the centers to the middle of their points. One without points starts
// again at any of them.
static void move_centers(float (*center)[MOST_PAIRS], const uint8_t *map,
                         const float *features, size_t n, int pairs, int count,
                         uint32_t *seed) {
  double sum[WV_MAX_CLASSES][MOST_PAIRS] = {{0}};
  size_t points[WV_MAX_CLASSES] = {0};
  for (size_t i = 0; i < n; ++i)
    points[map[i]]++;
  for (int p = 0; p < pairs; ++p)
    for (size_t i = 0; i < n; ++i)
      sum[map[i]][p] += features[(size_t)p * n + i];
  for (int k = 0; k < count; ++k)
    if (points[k] == 0)
      copy_point(center[k], features, n, pairs, next_random(seed) % n);
    else
      for (int p = 0; p < pairs; ++p)
        center[k][p] = (float)(sum[k][p] / (double)points[k]);
}

static void cluster_squares(uint8_t *map, const float *features, size_t n,
                            int pairs, int count, float *distance) {
  float center[WV_MAX_CLASSES][MOST_PAIRS];
  uint32_t seed = 1;
  pick_centers(center, features, n, pairs, count, distance, distance + n,
               &seed);
  for (int pass = 0; pass < 15; ++pass) {
    for (int k = 0; k < count; ++k)
      find_distances(distance + (size_t)k * n, features, n, pairs, center[k]);
    take_cheapest(map, distance, n, count);
    move_centers(center, map, features, n, pairs, count, &seed);
  }
}

// the classes and their matrices

typedef struct {
  int count;
  double mix[WV_MAX_CLASSES][MATRIX]; // over the matrix of the tile
  uint8_t *map;                       // the class of every square
} class_set;

// The bits of every square if all of them took a matrix over that of the tile
static void price_squares(float *bits, const wve_stats *stats, workspace *w,
                          const double *matrix) {
  static const size_t slots[3] = {DEPTH2, DEPTH1, SLOTS};
  // half a bit for each coefficient of a cell, which has 2 x 2 or 4 x 4
  static const double weight[2] = {2, 8};
  memset(bits, 0, stats->squares * sizeof(*bits));
  for (size_t at = 0; at < stats->squares; at += CHUNK) {
    w->logs.count = wv_min_size(CHUNK, stats->squares - at);
    for (int size = 0; size < 2; ++size) {
      wve_logs_clear(&w->logs);
      for (size_t slot = slots[size]; slot < slots[size + 1]; ++slot) {
        const wve_cells cells = wve_cells_part(
            &stats->turned, slot * stats->squares + at, w->logs.count);
        wve_energies(w->energy, CHUNK, matrix, stats->bands, &cells);
        for (int c = 0; c < stats->bands; ++c)
          wve_logs_add(&w->logs, w->energy + c * CHUNK, stats->noise);
      }
      wve_logs_read(bits + at, &w->logs, weight[size]);
    }
  }
}

// The squares of class k. Returns how many there are.
static size_t list_squares(uint32_t *list, const uint8_t *map, size_t n,
                           int k) {
  size_t count = 0;
  for (size_t i = 0; i < n; ++i) {
    list[count] = (uint32_t)i;
    count += map[i] == k;
  }
  return count;
}

// Copies the cells of the listed squares in the slots from first to before end,
// and no more than most of them
static void gather_cells(wve_cells *out, const wve_stats *stats,
                         const uint32_t *list, size_t count, size_t first,
                         size_t end, size_t most) {
  const size_t n = wv_min_size(count, most / (end - first));
  const int pairs = wve_pairs(stats->bands);
  out->count = n * (end - first);
  for (int p = 0; p < pairs; ++p)
    for (size_t slot = first; slot < end; ++slot) {
      const float *in = stats->turned.covariance +
                        (size_t)p * stats->turned.stride +
                        slot * stats->squares;
      float *to =
          out->covariance + (size_t)p * out->stride + (slot - first) * n;
      for (size_t i = 0; i < n; ++i)
        to[i] = in[list[wve_spread(i, n, count)]];
    }
}

// Fits a matrix further to the cells of the sample
static void refine_matrix(double *matrix, workspace *w, double noise, int wide,
                          int near) {
  w->fit.count = w->sample.count;
  wve_cells_turn(&w->fit, &w->sample, matrix);
  wve_log_fit(matrix, &w->fit, noise, wide, near, w->fitWork);
  wve_log_order(matrix, &w->fit);
}

// Takes out the classes without squares and numbers the others again
static void drop_empty_classes(class_set *c, size_t squares) {
  size_t count[WV_MAX_CLASSES] = {0};
  uint8_t number[WV_MAX_CLASSES] = {0};
  int kept = 0;
  for (size_t i = 0; i < squares; ++i)
    count[c->map[i]]++;
  for (int k = 0; k < c->count; ++k)
    if (count[k]) {
      memmove(c->mix[kept], c->mix[k], sizeof(c->mix[k]));
      number[k] = (uint8_t)kept++;
    }
  for (size_t i = 0; i < squares; ++i)
    c->map[i] = number[c->map[i]];
  c->count = kept;
}

// The part of the squares that each class has. Its logarithm is about what the
// map pays to name the class, and those who take it add 1e-3 to keep it finite.
static void find_shares(double *share, const class_set *c, size_t squares) {
  for (int k = 0; k < c->count; ++k)
    share[k] = 0;
  for (size_t i = 0; i < squares; ++i)
    share[c->map[i]] += 1.0 / (double)squares;
}

// Fits the matrix of every class to its squares and then gives every square the
// cheapest class, over and over until less than one square in a hundred changes
static void find_classes(class_set *c, const wve_stats *stats, workspace *w) {
  const size_t squares = stats->squares;
  const int pairs = find_correlations(w->features, stats);
  cluster_squares(c->map, w->features, squares, pairs, c->count, w->bits);
  for (int k = 0; k < c->count; ++k)
    set_identity(c->mix[k], stats->bands);
  for (int pass = 0; pass < 12; ++pass) {
    double share[WV_MAX_CLASSES];
    find_shares(share, c, squares);
    for (int k = 0; k < c->count; ++k) {
      float *bits = w->bits + (size_t)k * squares;
      const float nameBits = (float)-log2(share[k] + 1e-3);
      const size_t count = list_squares(w->list, c->map, squares, k);
      if (count * (SLOTS - DEPTH1) >= 64) { // or too few cells to fit
        gather_cells(&w->sample, stats, w->list, count, DEPTH1, SLOTS,
                     FIT_CELLS);
        refine_matrix(c->mix[k], w, stats->noise, pass == 0 ? 2 : 0,
                      pass == 0 ? 0 : 2);
      }
      price_squares(bits, stats, w, c->mix[k]);
      for (size_t i = 0; i < squares; ++i)
        bits[i] += nameBits;
    }
    if (take_cheapest(c->map, w->bits, squares, c->count) * 100 < squares)
      break;
  }
  drop_empty_classes(c, squares);
}

#define NEIGHBOUR_BITS 1.2 // that the map pays for a neighbour of another class
#define NAME_WEIGHT -0.3   // of the logarithm of a share, less with neighbours

// The class with the lowest cost for a square, with its neighbours as they are
static int cheapest_class(const class_set *c, const float *bits,
                          const double *nameBits, int y, int x, int rows,
                          int cols) {
  const size_t square = (size_t)y * (size_t)cols + (size_t)x;
  const uint8_t *at = c->map + square;
  double low = HUGE_VAL;
  int best = 0;
  for (int k = 0; k < c->count; ++k) {
    const int others = (y > 0 && at[-cols] != k) +
                       (y + 1 < rows && at[cols] != k) +
                       (x > 0 && at[-1] != k) + (x + 1 < cols && at[1] != k);
    const double cost = bits[(size_t)k * (size_t)(rows * cols) + square] +
                        nameBits[k] + NEIGHBOUR_BITS * others;
    best = cost < low ? k : best;
    low = cost < low ? cost : low;
  }
  return best;
}

// Gives the squares their class again, now with a price for the neighbours that
// have another one. The squares take turns like the colors of a chessboard, so
// the four neighbours of a square stay still while it chooses.
static void smooth_class_map(class_set *c, const wve_stats *stats,
                             workspace *w) {
  const int rows = stats->paddedRows / 16, cols = stats->paddedCols / 16;
  for (int k = 0; k < c->count; ++k)
    price_squares(w->bits + (size_t)k * stats->squares, stats, w, c->mix[k]);
  for (int pass = 0; pass < 4; ++pass) {
    double share[WV_MAX_CLASSES], nameBits[WV_MAX_CLASSES];
    find_shares(share, c, stats->squares); // the same for both colors
    for (int k = 0; k < c->count; ++k)
      nameBits[k] = NAME_WEIGHT * log2(share[k] + 1e-3);
    for (int color = 0; color < 2; ++color)
      for (int y = 0; y < rows; ++y)
        for (int x = (y + color) % 2; x < cols; x += 2)
          c->map[(size_t)y * (size_t)cols + (size_t)x] =
              (uint8_t)cheapest_class(c, w->bits, nameBits, y, x, rows, cols);
  }
  drop_empty_classes(c, stats->squares);
}

// Makes two matrices of the one of every class, for depths 1 and 2 and for
// depth 0
static void split_depths(double (*mix)[WV_MAX_CLASSES][MATRIX],
                         const class_set *c, const wve_stats *stats,
                         workspace *w) {
  for (int k = 0; k < c->count; ++k) {
    const size_t count = list_squares(w->list, c->map, stats->squares, k);
    for (int part = 0; part < 2; ++part) {
      const size_t first = classSlots[part], end = classSlots[part + 1];
      memcpy(mix[part][k], c->mix[k], sizeof(c->mix[k]));
      if (count * (end - first) < 32) // too few cells to fit
        continue;
      gather_cells(&w->sample, stats, w->list, count, first, end, FIT_CELLS);
      refine_matrix(mix[part][k], w, stats->noise, 0, 3);
    }
  }
}

// matrices as rotations
//
// The header does not send a matrix. It sends the angles of the plane rotations
// that make it, because then it is orthonormal whatever the rounding. Row k is
// axis k turned towards each of the axes after it, so it has bands - 1 - k
// angles. All the angles of a row have the same number of bits, from 2 to 11,
// or 0 when all of them are 0.
//
// The rows are done in order. After the angles of a row are rounded, the rows
// that are left have to be orthogonal to what the row became and not to what it
// was, so they are fixed before the next one. Every precision is tried, and the
// price of an error in the angles is the log cost of the rows from this one on.

// The cells that price a matrix. They are covariances of other components than
// the bands, and basis takes a row over the bands to a row over those.
typedef struct {
  wve_cells cells;
  size_t smallCells; // the first ones, of 2 x 2 coefficients
  double basis[MATRIX];
  double weight; // cells of the tile for each of these
  double noise;
  float *energy;
} pricing;

// A matrix some of whose rows are rotations already
typedef struct {
  double rotated[MATRIX]; // the product of the rotations, axes in its columns
  double rest[MATRIX];    // the rows that are left, over those axes
  int32_t angle[WV_MAX_BANDS]; // of the last row done
  double cost;
} attempt;

static void turn_columns(double *m, int rows, int bands, int i, int j,
                         double cosine, double sine) {
  for (int r = 0; r < rows; ++r) {
    const double a = m[r * bands + i], b = m[r * bands + j];
    m[r * bands + i] = cosine * a + sine * b;
    m[r * bands + j] = cosine * b - sine * a;
  }
}

// Makes the rows from first on orthonormal, one after the other, and 0 in the
// columns before first. Takes the axes when a row depends on the ones before.
static void make_orthonormal(double *m, int first, int bands) {
  for (int i = first; i < bands; ++i) {
    double *row = m + i * bands, square = 0;
    for (int k = 0; k < first; ++k)
      row[k] = 0;
    for (int pass = 0; pass < 2; ++pass) // the second one takes the rounding
      for (int j = first; j < i; ++j) {
        double along = 0;
        for (int k = first; k < bands; ++k)
          along += row[k] * m[j * bands + k];
        for (int k = first; k < bands; ++k)
          row[k] -= along * m[j * bands + k];
      }
    for (int k = first; k < bands; ++k)
      square += row[k] * row[k];
    if (!(square > 1e-12)) {
      for (int k = first * bands; k < bands * bands; ++k)
        m[k] = k % (bands + 1) == 0;
      return;
    }
    for (int k = first; k < bands; ++k)
      row[k] /= sqrt(square);
  }
}

// About what the header takes for the n angles of a row
static double price_angles(const int32_t *angle, int n, int bits) {
  double sum = 0;
  for (int i = 0; i < n; ++i)
    sum += 2 * log2(abs(angle[i]) + 1) + 1.5;
  if (bits == 0)
    return 2;
  return 2 + (sum < (bits + 1) * n ? sum : (bits + 1) * n);
}

// Bits of the components from k on, for row k as the decoder will have it and
// the rest of the attempt
static double price_rows(const pricing *p, const attempt *t, int k) {
  const int bands = p->cells.bands, left = bands - k;
  double rows[MATRIX], sum = 0;
  for (int r = k; r < bands; ++r)
    for (int b = 0; b < bands; ++b) {
      double s = r == k ? t->rotated[b * bands + k] : 0;
      for (int axis = k + 1; axis < bands && r > k; ++axis)
        s += t->rest[r * bands + axis] * t->rotated[b * bands + axis];
      rows[(r - k) * bands + b] = s;
    }
  for (int r = 0; r < left; ++r) {
    double s[WV_MAX_BANDS] = {0};
    for (int b = 0; b < bands; ++b)
      for (int c = 0; c < bands; ++c)
        s[c] += rows[r * bands + b] * p->basis[b * bands + c];
    memcpy(rows + r * bands, s, (size_t)bands * sizeof(*s));
  }
  wve_energies(p->energy, ENERGIES, rows, left, &p->cells);
  for (int r = 0; r < left; ++r) {
    const float *energy = p->energy + r * ENERGIES;
    sum += wve_log_sum(energy, p->smallCells, p->noise) / 4 +
           wve_log_sum(energy + p->smallCells, p->cells.count - p->smallCells,
                       p->noise);
  }
  return 8 * p->weight * sum; // half a bit for each of 16 coefficients
}

// Finds the angles of row k with so many bits, and turns both matrices by what
// is left of them after the rounding
static void turn_row(attempt *t, int k, int bits, int bands) {
  double *row = t->rest + k * bands;
  if (row[k] < 0) // a row and its opposite are as good
    for (int i = k; i < bands; ++i)
      row[i] = -row[i];
  for (int i = bands - 1; i > k; --i) {
    const double unit = PI / 2 / (1 << bits);
    long angle = bits ? lrint(atan2(row[i], row[k]) / unit) : 0;
    angle = angle < (1 << bits) - 1 ? angle : (1 << bits) - 1;
    t->angle[i - k - 1] = (int32_t)angle;
    if (angle != 0) {
      const double cosine = cos((double)angle * unit);
      const double sine = sin((double)angle * unit);
      turn_columns(t->rotated, bands, bands, k, i, cosine, sine);
      turn_columns(t->rest + k * bands, bands - k, bands, k, i, cosine, sine);
    }
    row[k] = fabs(row[k]);
  }
}

// Does row k with angles of so many bits, and fixes the ones after it
static void try_precision(attempt *t, const attempt *before, const pricing *p,
                          int k, int bits) {
  const int bands = p->cells.bands;
  *t = *before;
  turn_row(t, k, bits, bands);
  make_orthonormal(t->rest, k + 1, bands);
  t->cost = price_rows(p, t, k) + price_angles(t->angle, bands - 1 - k, bits);
}

// The first rows of an orthonormal matrix as rotations, each row with the
// precision that takes the fewest bits
static void factor_into_rotations(wv_rotations *out, const double *matrix,
                                  int components, const pricing *p) {
  const int bands = p->cells.bands;
  attempt best, t, before;
  memset(out, 0, sizeof(*out));
  set_identity(before.rotated, bands);
  memcpy(before.rest, matrix, (size_t)(bands * bands) * sizeof(*matrix));
  for (int k = 0; k < components && k < bands - 1; ++k) {
    try_precision(&best, &before, p, k, 0);
    for (int bits = 2; bits <= 11; ++bits) {
      try_precision(&t, &before, p, k, bits);
      if (t.cost < best.cost) {
        best = t;
        out->bits[k] = bits;
      }
    }
    memcpy(out->angle[k], best.angle,
           (size_t)(bands - 1 - k) * sizeof(*best.angle));
    before = best;
  }
}

// the components that are worth their bits
//
// Without classes a tile may leave out its last components. One stays when it
// takes more off the squared error than its bits are worth. A rough quantizer
// says what it takes off and how many levels it leaves.

#define ROUNDING 0.36f // a coefficient of .64 steps or more is not lost
#define SHRINK 0.06f   // steps that a level comes back nearer to 0
#define BIT_PRICE 0.15 // the error that a bit is worth, in squared steps
#define LEVEL_BITS 5   // of a level that is not 0
#define ANGLE_BITS 6   // of an angle of the row

typedef struct {
  double error;  // that is taken off
  double levels; // that are not 0
} savings;

static void add_savings(savings *s, const float *x, size_t n, float step) {
  const float scale = 1 / step;
  for (size_t at = 0; at + 16 <= n; at += 1024) {
    const size_t end = wv_min_size(at + 1024, n);
    float error[16] = {0}, levels[16] = {0};
    for (size_t i = at; i + 16 <= end; i += 16)
      for (size_t l = 0; l < 16; ++l) {
        const float a = fabsf(x[i + l]);
        const float level = floorf(a * scale + ROUNDING);
        const float coded = level > 0 ? 1 : 0;
        const float left = a - (level - SHRINK * coded) * step;
        error[l] += a * a - left * left;
        levels[l] += coded;
      }
    for (int l = 0; l < 16; ++l) {
      s->error += error[l];
      s->levels += levels[l];
    }
  }
}

// What a component saves in a subband that starts at x. row is its row of the
// matrix over the principal components.
static void add_subband_savings(savings *s, const float *x, size_t plane,
                                const double *row, int bands, float *line,
                                double step) {
  for (size_t at = 0; at < plane; at += CHUNK) {
    const size_t len = wv_min_size(CHUNK, plane - at);
    wve_apply(line, 0, row, 1, bands, x + at, plane, len);
    add_savings(s, line, len, (float)step);
  }
}

// Up to the last component that is worth it, and one at least
static int count_components(const wve_stats *stats, workspace *w, double step) {
  const size_t bands = (size_t)stats->bands;
  const size_t area = (size_t)stats->paddedRows * (size_t)stats->paddedCols;
  size_t components = bands;
  for (; components > 1; --components) {
    const double *row = stats->fitted + (components - 1) * bands;
    savings s = {0, 0};
    add_subband_savings(&s, stats->coef, area >> (2 * stats->depths), row,
                        stats->bands, w->energy, step);
    for (int depth = stats->depths - 1; depth >= 0; --depth) {
      const size_t plane = area >> (2 * (depth + 1));
      for (size_t i = 1; i <= 3; ++i)
        add_subband_savings(&s, stats->coef + i * bands * plane, plane, row,
                            stats->bands, w->energy, step);
    }
    if (s.error > BIT_PRICE * step * step *
                      (LEVEL_BITS * s.levels + ANGLE_BITS * (double)bands))
      break;
  }
  return (int)components;
}

// all of it

// Writes the matrix of the tile. The cells that price it are those of the
// depths that will use it alone.
static void set_tile_matrix(wv_tile *tile, wv_rotations *mix,
                            const wve_stats *stats, workspace *w, int classes) {
  const wve_cells all = classes
                            ? wve_cells_part(&stats->cells, stats->coarse,
                                             stats->cells.count - stats->coarse)
                            : all_cells(stats);
  const int bands = stats->bands;
  double matrix[MATRIX];
  pricing p;
  wve_cells_sample(&w->sample, &all, PRICED);
  p.cells = w->sample;
  p.smallCells = 0;
  p.weight = (double)all.count / (double)w->sample.count;
  p.noise = stats->noise;
  p.energy = w->energy;
  // The cells are those of the principal components, so a row over the bands
  // goes to them with the transpose.
  for (int i = 0; i < bands * bands; ++i)
    p.basis[i] = stats->principal[i % bands * bands + i / bands];
  multiply(matrix, stats->fitted, stats->principal, bands, 0);
  factor_into_rotations(mix, matrix, tile->components, &p);
  wve_rotations_matrix(tile->mix, mix, bands, tile->components);
}

// Writes the matrices of the classes. They go on top of the matrix of the tile
// as the decoder has it, which the rounding of the angles has turned a little.
static void set_class_matrices(wv_tile *tile,
                               wv_rotations (*classMix)[WV_MAX_CLASSES],
                               const class_set *c, const wve_stats *stats,
                               workspace *w) {
  double fitted[2][WV_MAX_CLASSES][MATRIX];
  double sent[MATRIX], matrix[MATRIX];
  const int bands = stats->bands;
  pricing p;
  split_depths(fitted, c, stats, w);
  for (int i = 0; i < bands * bands; ++i)
    sent[i] = tile->mix[i / bands][i % bands] / 16384.0;
  multiply(matrix, stats->fitted, stats->principal, bands, 0);
  multiply(p.basis, sent, matrix, bands, 1);
  p.noise = stats->noise;
  p.energy = w->energy;
  for (int k = 0; k < c->count; ++k) {
    const size_t count = list_squares(w->list, c->map, stats->squares, k);
    for (int part = 0; part < 2; ++part) {
      const size_t first = classSlots[part], end = classSlots[part + 1];
      gather_cells(&w->sample, stats, w->list, count, first, end, PRICED);
      p.cells = w->sample;
      p.smallCells =
          part == 0 ? w->sample.count / (end - first) * (DEPTH1 - DEPTH2) : 0;
      p.weight = (double)(count * (end - first)) / (double)w->sample.count;
      multiply(matrix, fitted[part][k], p.basis, bands, 1);
      make_orthonormal(matrix, 0, bands);
      factor_into_rotations(&classMix[part][k], matrix, bands, &p);
      wve_rotations_matrix(tile->classMix[part][k], &classMix[part][k], bands,
                           bands);
    }
  }
}

int wve_choose_matrices(wv_tile *tile, wv_rotations *mix,
                        wv_rotations (*classMix)[WV_MAX_CLASSES], int *found,
                        wve_stats *stats, double step, int classes,
                        double noiseFloor) {
  class_set c;
  workspace w;
  if (make_workspace(&w, stats) != WV_OK)
    return WV_MEMORY;
  *found = 1;
  classes = stats->bands > 1 ? classes : 0;
  fit_tile_matrix(stats, &w, noiseFloor * step * step);
  c.map = w.map;
  c.count = classes > 1 ? classes : 1;
  set_identity(c.mix[0], stats->bands);
  if (classes > 1) {
    find_classes(&c, stats, &w);
    *found = c.count > 1;
    if (*found)
      smooth_class_map(&c, stats, &w);
  }
  if (*found) {
    tile->hasClassMix = classes > 0;
    tile->classes = c.count;
    tile->components =
        classes > 0 ? stats->bands : count_components(stats, &w, step);
    memcpy(tile->classMap, c.map, stats->squares);
    set_tile_matrix(tile, mix, stats, &w, classes);
    if (classes > 0)
      set_class_matrices(tile, classMix, &c, stats, &w);
  }
  free_workspace(&w);
  return WV_OK;
}
