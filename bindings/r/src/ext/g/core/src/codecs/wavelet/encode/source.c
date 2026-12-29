// What the encoder codes of a tile, in two steps.
//
// The source is the tile as it came, made easy to transform. Pixels without
// data get values that cost little, and the sides grow to a multiple of 64 by
// repeating the last row and column. The decoder drops what it gets there,
// because it knows the mask and the sides, and the error only counts the pixels
// with data. The source also brings the references to the grid of the tile.
//
// A variant is the source with one choice of alignment and prediction. Its
// signal is what remains to code, the bands lined up and without what the
// references say of them. There are two at most, with the bands where they came
// and aligned. tile.c makes quick trials of both and goes on with the one that
// costs less.

#include "trial.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// What the search of the clouds takes for noise, in squared steps. It is the
// usual noise floor of tile.c for a step .7 times as large.
#define CLOUD_NOISE (0.15 * .49)

// the source

static void set_means_and_range(wve_source *source) {
  const size_t area = (size_t)source->rows * (size_t)source->cols;
  int lowest = 65536, highest = 0;
  for (int b = 0; b < source->bands; ++b) {
    const uint16_t *band = source->pixels + (size_t)b * area;
    uint64_t sum = 0;
    size_t count = 0;
    int low = 65536, high = 0;
    for (size_t i = 0; i < area; ++i) {
      const int v = band[i];
      count += v != 0;
      sum += (uint64_t)v;
      low = v != 0 && v < low ? v : low;
      high = v > high ? v : high;
    }
    source->mean[b] = count ? (double)sum / (double)count : 1;
    lowest = wv_min(low, lowest);
    highest = wv_max(high, highest);
  }
  source->minPixel = lowest;
  source->maxPixel = highest;
}

// Counts the pixels with data. Sets holes when some have none, and hasData when
// that or the padding leaves places where nothing counts.
static int find_holes(wve_source *source) {
  const size_t rows = (size_t)source->rows, cols = (size_t)source->cols;
  const size_t all = (size_t)source->bands * rows * cols;
  const uint16_t *pixel = source->pixels;
  source->dataCount = 0;
  for (size_t i = 0; i < all; ++i)
    source->dataCount += source->pixels[i] != 0;
  if (source->dataCount == all && source->rows == source->paddedRows &&
      source->cols == source->paddedCols)
    return WV_OK;
  source->hasData = calloc(source->area, 1);
  if (source->hasData == NULL)
    return WV_MEMORY;
  for (int b = 0; b < source->bands; ++b)
    for (size_t y = 0; y < rows; ++y, pixel += cols) {
      uint8_t *has = source->hasData + y * (size_t)source->paddedCols;
      for (size_t x = 0; x < cols; ++x)
        has[x] |= pixel[x] != 0;
    }
  if (source->dataCount == all)
    return WV_OK;
  source->holes = malloc(all);
  if (source->holes == NULL)
    return WV_MEMORY;
  for (size_t i = 0; i < all; ++i)
    source->holes[i] = source->pixels[i] == 0;
  return WV_OK;
}

static int code_mask(wve_source *source) {
  const size_t room =
      (size_t)source->bands * (size_t)source->rows * (size_t)source->cols +
      4096; // a byte for every pixel is far more than it takes
  source->maskBytes = malloc(room);
  if (source->maskBytes == NULL)
    return WV_MEMORY;
  return wve_mask_write(source->maskBytes, room, &source->maskSize,
                        source->holes, source->bands, source->rows,
                        source->cols);
}

// A plane of rows x cols samples grows in place to the padded size, with copies
// of its last column and row
static void pad_plane(float *plane, const wve_source *source) {
  const size_t cols = (size_t)source->cols;
  const size_t paddedCols = (size_t)source->paddedCols;
  for (size_t y = (size_t)source->rows; y-- > 0;) {
    float *row = plane + y * paddedCols;
    memmove(row, plane + y * cols, cols * sizeof(*row));
    for (size_t x = cols; x < paddedCols; ++x)
      row[x] = row[cols - 1];
  }
  for (size_t y = (size_t)source->rows; y < (size_t)source->paddedRows; ++y)
    memcpy(plane + y * paddedCols, plane + (y - 1) * paddedCols,
           paddedCols * sizeof(*plane));
}

// The pixels as numbers, without holes and with the padding
static int fill_values(wve_source *source) {
  const size_t area = (size_t)source->rows * (size_t)source->cols;
  const size_t all = (size_t)source->bands * area;
  int e = WV_OK;
  for (size_t i = 0; i < all; ++i)
    source->values[i] = source->pixels[i];
  if (source->holes != NULL)
    e = wve_fill_holes(source->values, source->holes, source->bands,
                       source->rows, source->cols);
  // from the last band, as each one moves to where the next ones stand
  for (size_t b = (size_t)source->bands; area != source->area && b-- > 0;) {
    float *plane = source->values + b * source->area;
    memmove(plane, source->values + b * area, area * sizeof(*plane));
    pad_plane(plane, source);
  }
  return e;
}

// The references on the grid of the tile, with the same reduction and the same
// padding as in the decoder
static int reduce_refs(wve_source *source, const wv_ref *ref, int refs) {
  const size_t paddedCols = (size_t)source->paddedCols;
  void *work = malloc(wv_predict_work());
  source->refPixels =
      malloc((size_t)refs * source->area * sizeof(*source->refPixels));
  source->ref = ref;
  source->refs = refs;
  for (int r = 0; r < refs && work != NULL && source->refPixels != NULL; ++r) {
    uint16_t *plane = source->refPixels + (size_t)r * source->area;
    wv_ref_reduce(plane, paddedCols, source->rows, source->cols, &ref[r], work);
    for (int y = 0; y < source->paddedRows; ++y) {
      uint16_t *row = plane + (size_t)y * paddedCols;
      if (y >= source->rows)
        memcpy(row, row - paddedCols, paddedCols * sizeof(*row));
      for (int x = source->cols; x < source->paddedCols; ++x)
        row[x] = row[x - 1];
    }
  }
  free(work);
  return work == NULL || source->refPixels == NULL ? WV_MEMORY : WV_OK;
}

int wve_source_make(wve_source *source, const uint16_t *x, int bands, int rows,
                    int cols, const wv_ref *ref, int refs) {
  int e;
  memset(source, 0, sizeof(*source));
  source->bands = bands;
  source->rows = rows;
  source->cols = cols;
  source->paddedRows = (rows + 63) / 64 * 64;
  source->paddedCols = (cols + 63) / 64 * 64;
  source->area = (size_t)source->paddedRows * (size_t)source->paddedCols;
  source->pixels = x;
  source->values =
      malloc((size_t)bands * source->area * sizeof(*source->values));
  if (source->values == NULL)
    return WV_MEMORY;
  set_means_and_range(source);
  e = find_holes(source);
  if (e == WV_OK && source->holes != NULL)
    e = code_mask(source);
  if (e == WV_OK && refs > 0)
    e = reduce_refs(source, ref, refs);
  return e == WV_OK ? fill_values(source) : e;
}

void wve_source_free(wve_source *source) {
  free(source->values);
  free(source->holes);
  free(source->hasData);
  free(source->maskBytes);
  free(source->refPixels);
  memset(source, 0, sizeof(*source));
}

// a variant, before its alignment and its prediction

void wve_variant_free(wve_variant *variant) {
  free(variant->signal);
  free(variant->prediction);
  free(variant->needed);
  wve_stats_free(variant->stats);
  memset(variant, 0, sizeof(*variant));
}

static int make_variant(wve_variant *variant, const wve_source *source,
                        int aligned) {
  const size_t samples = (size_t)source->bands * source->area;
  wv_tile *tile = &variant->tile;
  memset(variant, 0, sizeof(*variant));
  variant->source = source;
  variant->signal = malloc(samples * sizeof(*variant->signal));
  if (variant->signal == NULL)
    return WV_MEMORY;
  tile->bands = source->bands;
  tile->rows = source->rows;
  tile->cols = source->cols;
  tile->refs = source->refs;
  tile->paddedRows = source->paddedRows;
  tile->paddedCols = source->paddedCols;
  tile->depths = wv_max_depths(source->paddedRows, source->paddedCols);
  tile->aligned = aligned;
  tile->components = tile->classes = 1;
  tile->maskBytes = source->maskSize;
  tile->minPixel = 1;
  tile->maxPixel = 65535;
  memcpy(variant->signal, source->values, samples * sizeof(*variant->signal));
  memcpy(variant->mean, source->mean, sizeof(variant->mean));
  if (source->hasData == NULL)
    return WV_OK;
  variant->needed = malloc(source->area);
  if (variant->needed == NULL)
    return WV_MEMORY;
  memcpy(variant->needed, source->hasData, source->area);
  return WV_OK;
}

int wve_variant_plain(wve_variant *variant, const wve_source *source) {
  return make_variant(variant, source, 0);
}

// the alignment

// Marks as needed all that is within reach steps of a sample that already is. A
// step goes to one of the four neighbours. The distances take a pass from the
// first sample and another one from the last.
static int widen_needed(uint8_t *needed, int rows, int cols, int reach) {
  const size_t row = (size_t)cols;
  int *distance = malloc((size_t)rows * row * sizeof(*distance));
  if (distance == NULL)
    return WV_MEMORY;
  for (int y = 0; y < rows; ++y)
    for (int x = 0; x < cols; ++x) {
      const size_t i = (size_t)y * row + (size_t)x;
      int d = needed[i] ? 0 : reach + 1;
      d = y > 0 ? wv_min(d, distance[i - row] + 1) : d;
      d = x > 0 ? wv_min(d, distance[i - 1] + 1) : d;
      distance[i] = d;
    }
  for (int y = rows - 1; y >= 0; --y)
    for (int x = cols - 1; x >= 0; --x) {
      const size_t i = (size_t)y * row + (size_t)x;
      int d = distance[i];
      d = y + 1 < rows ? wv_min(d, distance[i + row] + 1) : d;
      d = x + 1 < cols ? wv_min(d, distance[i + 1] + 1) : d;
      distance[i] = d;
      needed[i] = d <= reach;
    }
  free(distance);
  return WV_OK;
}

// The most pixels that any band moves, rounded up. A shift counts 1/64 pixel
// for a cloud of height 4, so shift times height is in 1/256 pixel.
static int longest_shift(const wv_tile *tile) {
  const int blocks = tile->paddedRows / 64 * (tile->paddedCols / 64);
  int shift = 0, height = 0;
  for (int b = 0; b < tile->bands; ++b)
    for (int axis = 0; axis < 2; ++axis)
      shift = wv_max(shift, abs(tile->shift[b][axis]));
  for (int i = 0; i < blocks; ++i)
    height = wv_max(height, tile->cloudHeight[i]);
  return (shift * height + 255) / 256;
}

// Makes the variant with the bands lined up. The clouds have their heights from
// the bands of the tile alone, and then the references, if any, say how far
// every band moves. *found is 0 for a tile that has nothing to line up.
static int make_aligned_variant(wve_variant *variant, int *found,
                                const wve_source *source, double noise) {
  wv_tile *tile = &variant->tile;
  int e = make_variant(variant, source, 1);
  if (e == WV_OK)
    e = wve_find_shift(tile, found, source->values, noise);
  if (e == WV_OK && *found && source->refs > 0)
    e = wve_find_shift_to_refs(tile, source->refPixels, source->values, noise);
  if (e == WV_OK && *found)
    e = wve_align(variant->signal, tile);
  // and two pixels more, because a shift between pixels mixes neighbours
  if (e == WV_OK && *found && variant->needed != NULL)
    e = widen_needed(variant->needed, tile->paddedRows, tile->paddedCols,
                     longest_shift(tile) + 2);
  return e;
}

// the prediction

// The mean of a band without its prediction, which may be NULL. It is over the
// samples that are needed, all of them when needed is NULL.
static double find_mean(const float *band, const int32_t *prediction,
                        const uint8_t *needed, size_t area) {
  double sum = 0;
  size_t count = 0;
  for (size_t i = 0; i < area; ++i)
    if (needed == NULL || needed[i]) {
      sum += prediction != NULL ? band[i] - (float)prediction[i] : band[i];
      ++count;
    }
  return sum / (double)count;
}

// Whether the header can send the means that a prediction leaves. Its weights
// follow the detail, so on a wild tile they may miss the brightness by more
// than any pixel holds. The unit of a mean is half a pixel or more.
static int means_fit(const wve_variant *variant, const uint8_t *needed) {
  const size_t area = variant->source->area;
  int fit = 1;
  for (size_t b = 0; b < (size_t)variant->source->bands; ++b)
    fit &= fabs(find_mean(variant->signal + b * area,
                          variant->prediction + b * area, needed, area)) <
           WV_MAX_MEAN / 2 - 1;
  return fit;
}

// Leaves in the signal what the references do not say of the bands. The tile
// loses its window when the header could not send the rest.
static int subtract_prediction(wve_variant *variant, const uint8_t *needed) {
  const wve_source *source = variant->source;
  const size_t samples = (size_t)source->bands * source->area;
  void *work = malloc(wv_predict_work());
  variant->prediction = malloc(samples * sizeof(*variant->prediction));
  if (work == NULL || variant->prediction == NULL) {
    free(work);
    return WV_MEMORY;
  }
  wv_predict(variant->prediction, &variant->tile, source->ref, work);
  free(work);
  if (!means_fit(variant, needed)) {
    free(variant->prediction);
    variant->prediction = NULL;
    variant->tile.window = 0;
    return WV_OK;
  }
  for (size_t i = 0; i < samples; ++i)
    variant->signal[i] -= (float)variant->prediction[i];
  return WV_OK;
}

// Gives new values to the samples that nobody needs. The fill of the source was
// smooth, and the prediction that was taken from it is not.
static int refill_unneeded(wve_variant *variant) {
  const wve_source *source = variant->source;
  const size_t samples = (size_t)source->bands * source->area;
  uint8_t *holes = malloc(samples);
  int e;
  if (holes == NULL)
    return WV_MEMORY;
  for (size_t i = 0; i < samples; ++i)
    holes[i] = !variant->needed[i % source->area];
  e = wve_fill_holes(variant->signal, holes, source->bands, source->paddedRows,
                     source->paddedCols);
  free(holes);
  return e;
}

// Takes the prediction from the signal and finds the means of what is left
static int predict_signal(wve_variant *variant) {
  const wve_source *source = variant->source;
  const uint8_t *needed = variant->needed;
  size_t count = needed == NULL ? source->area : 0;
  int e = WV_OK;
  for (size_t i = 0; i < source->area && needed != NULL; ++i)
    count += needed[i];
  if (variant->tile.window)
    e = subtract_prediction(variant, needed);
  if (e == WV_OK && count < source->area)
    e = refill_unneeded(variant);
  for (size_t b = 0; b < (size_t)source->bands && e == WV_OK; ++b)
    variant->mean[b] = find_mean(variant->signal + b * source->area, NULL,
                                 needed, source->area);
  return e;
}

// all of it

// What mix.c needs to know of the signal
static int make_stats(wve_variant *variant) {
  const wve_source *source = variant->source;
  const size_t area = source->area;
  float *centered = malloc((size_t)source->bands * area * sizeof(*centered));
  int e;
  if (centered == NULL)
    return WV_MEMORY;
  for (int b = 0; b < source->bands; ++b) {
    const float mean = (float)variant->mean[b];
    for (size_t i = (size_t)b * area; i < (size_t)(b + 1) * area; ++i)
      centered[i] = variant->signal[i] - mean;
  }
  e = wve_stats_make(&variant->stats, centered, source->bands,
                     source->paddedRows, source->paddedCols);
  free(centered);
  return e;
}

int wve_variants_make(wve_variant variants[2], int *count,
                      const wve_source *source, double step) {
  int found = 0;
  int e = make_variant(&variants[0], source, 0);
  if (e == WV_OK && source->bands > 1)
    e = make_aligned_variant(&variants[1], &found, source,
                             CLOUD_NOISE * step * step);
  *count = 1 + found;
  for (int i = 0; i < *count && e == WV_OK; ++i) {
    if (source->refs > 0)
      e = wve_choose_refs(&variants[i].tile, source, variants[i].signal, step);
    if (e == WV_OK && source->refs > 0)
      e = predict_signal(&variants[i]);
    if (e == WV_OK)
      e = make_stats(&variants[i]);
  }
  return e;
}
