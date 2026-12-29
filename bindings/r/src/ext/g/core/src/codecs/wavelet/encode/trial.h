// What the files that search for the best tile share. A source is the tile as
// it came. A variant is the source with one choice of alignment and prediction.
// A trial is a variant coded with some matrices and a step.
//
// tile.c makes the source and its variants (source.c), codes many trials
// (trial.c) and keeps the smallest one that is under the asked error.

#ifndef GEOZL_WAVELET_ENCODE_TRIAL_H
#define GEOZL_WAVELET_ENCODE_TRIAL_H

#include "encoder.h"

typedef struct {
  int bands, rows, cols;
  int paddedRows, paddedCols; // up to a multiple of 64
  size_t area;                // paddedRows x paddedCols
  const uint16_t *pixels;     // bands x rows x cols, 0 without data
  float *values;    // the padded bands, with something in place of the holes
  uint8_t *holes;   // bands x rows x cols, 1 without data, NULL without holes
  uint8_t *hasData; // area, 1 where some band has data, NULL when all of it has
  uint8_t *maskBytes; // the holes as they are sent
  size_t maskSize;
  double mean[WV_MAX_BANDS];
  int minPixel, maxPixel; // of the pixels with data
  size_t dataCount;       // of them, the error is over these alone
  int refs;               // bands that may predict this tile
  const wv_ref *ref;
  uint16_t *refPixels; // these on the grid of the tile, refs x area
} wve_source;

typedef struct {
  const wve_source *source;
  wv_tile tile;        // the fields that this choice sets
  float *signal;       // bands x area, aligned and without their prediction
  int32_t *prediction; // in pixels, bands x area, or NULL
  uint8_t *needed;     // area, 1 for a sample that some pixel with data needs,
                       // NULL when all of them are
  double mean[WV_MAX_BANDS]; // of the signal
  wve_stats *stats;          // from which mix.c makes the matrices
} wve_variant;

typedef struct {
  wv_tile tile; // all that its header says
  wv_rotations mix,
      classMix[2][WV_MAX_CLASSES]; // the matrices as they are sent
  int classesAsked;  // classes and noise floor that the matrices were made for
  double noiseFloor; // in squared steps
  double step;
  double sse;  // squared error over the pixels with data
  double cost; // sse and the price of the bits
  uint8_t *bytes;
  size_t size;
} wve_trial;

// How much work a trial does
typedef struct {
  int sweeps;      // of the search of the levels
  int rounds;      // that correct what the levels aim at
  int roundSweeps; // of the search after each of them
  int ownFilters;  // whether the tile may have filters of its own
  int fillRounds;  // that make the samples cheap that nobody sees
} wve_effort;

// The memory of the trials. The samples of all the bands are bands x area.
typedef struct {
  float *components;     // of the bands, less their means
  float *coef;           // of the components
  float *target;         // what the high levels aim at, in half steps
  float *magnitude;      // the same without its sign
  float *half, *quarter; // components at a half and a quarter of the size
  float *error;          // of the bands, and memory for other steps
  uint16_t *levels;      // the high ones without their sign
  uint8_t *quantizers;   // of the high levels
  uint8_t *contexts;     // and what the reader expects of them
  uint8_t *weight;       // of the samples for a constant filter
  int32_t *lowLevels;    // with their sign
  int32_t *signedLevels; // all of them, the reader's code changes them
  int32_t *samples;      // components at the full size and then bands
  int32_t *smaller[2];   // components at the sizes before
  void *work;  // of whichever step runs, as large as the hungriest one needs
  size_t room; // for the bytes of a tile
  void *block;
} wve_buffers;

// The number that stands for a step in the header, step = 2^(number/1024 - 3)
int wve_step_index(double step);

// source.c
int wve_source_make(wve_source *source, const uint16_t *x, int bands, int rows,
                    int cols, const wv_ref *ref, int refs);
void wve_source_free(wve_source *source);
// The variants worth a try, with the bands as they came and aligned
int wve_variants_make(wve_variant variants[2], int *count,
                      const wve_source *source, double step);
void wve_variant_free(wve_variant *variant);
// The source without alignment, prediction and statistics
int wve_variant_plain(wve_variant *variant, const wve_source *source);

// predict.c, sets the window of a tile and the weights of its references for
// the bands in signal
int wve_choose_refs(wv_tile *tile, const wve_source *source,
                    const float *signal, double step);

// trial.c
int wve_trial_make(wve_trial *trial, const wve_source *source);
void wve_trial_free(wve_trial *trial);
// Copies everything but the bytes
void wve_trial_copy(wve_trial *to, const wve_trial *from);
// Takes the nearest step that a header has, and the means in its units
void wve_trial_step(wve_trial *trial, const wve_variant *variant, double step);

// One memory for the trials of any of these variants
int wve_buffers_make(wve_buffers *b, const wve_variant *variant, int variants);
void wve_buffers_free(wve_buffers *b);
// Codes the variant with the matrices and the step of trial, and sets the rest
// of it
int wve_code_trial(wve_trial *trial, const wve_variant *variant,
                   const wve_effort *effort, wve_buffers *b);

#endif // GEOZL_WAVELET_ENCODE_TRIAL_H
