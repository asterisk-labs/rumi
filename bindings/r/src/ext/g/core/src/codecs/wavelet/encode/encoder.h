// The encoder of a tile, which writes what wv_decode reads, and the table of
// contents of this folder. A tile goes through the files in this order, and the
// ones further to the right are called by the one above them.
//
//   tile.c           wv_encode, the way in. Tries some of the choices below and
//                    some steps, and keeps the smallest tile under the error.
//     source.c       The source is the tile as it came, padded and with its
//                    holes filled. A variant is the source with one choice of
//                    alignment and prediction. Both are in trial.h.
//       mask.c       where there is no data, as bytes
//       fill.c       values for the pixels without data
//       align.c      lines up the bands of a tile with clouds
//       predict.c    how much each reference says of each band, in trial.h
//     mix.c          the matrices that make components of the bands
//     trial.c        codes a variant with some matrices and a step, in trial.h
//       wave.c       the wavelet
//       trellis.c    the levels that cost least, counting error and bits
//       filter.c     the filters that follow the wavelet
//       levels.c     the levels as bytes
//       tile_header.c  everything else as bytes
//
// predict.c and mix.c share log_cost.c, what a matrix or a prediction would
// cost in bits, and algebra.c, with eigenvectors, linear systems and products.
//
// All that happens before the levels is a choice, made in floating point. A
// different one gives another frame, and the decoder reads it just as well.
// From the levels on the encoder runs the integer code of the decoder, so that
// both see the same pixels.
//
// The planes of a tile follow each other and have paddedRows x paddedCols
// samples, both multiples of 64. Coefficients and levels have the order of
// wv_levels_read, first the low band and then HL, LH and HH of every depth from
// the coarsest one, each with one plane for every component. The high
// coefficients or levels are the same array without the low band.
//
// Functions that return int give a WV_ status. The ones without a work argument
// take their memory from malloc and give WV_MEMORY when there is none. The ones
// that write bytes set their size. They give WV_NO_FIT when the room is too
// small or the format cannot hold a value.

#ifndef GEOZL_WAVELET_ENCODE_ENCODER_H
#define GEOZL_WAVELET_ENCODE_ENCODER_H

#include "codecs/wavelet/decode/tile.h"

// tile.c. Codes a tile whose root mean square error, over its pixels with data,
// is at most rmse. x has bands x rows x cols pixels, 0 for one without data,
// and at least one pixel has some.
// ref lists the bands that may predict it, as the decoder will have them.
// WV_NO_FIT says that no step is fine enough or that the tile does not fit in
// room. wv_encode_bound bytes hold any tile.
size_t wv_encode_bound(int bands, int rows, int cols);
int wv_encode(uint8_t *dst, size_t room, size_t *size, const uint16_t *x,
              int bands, int rows, int cols, double rmse, const wv_ref *ref,
              int refs);

// mask.c. Writes where holes, bands x rows x cols, is 1 and not 0.
int wve_mask_write(uint8_t *dst, size_t room, size_t *size,
                   const uint8_t *holes, int bands, int rows, int cols);

// fill.c. Gives values to the pixels of x where holes is 1, in place, both
// bands x rows x cols. Where every band has a hole the values fade into a
// smooth plane. Where only some have one they take the nearest value of the
// band.
int wve_fill_holes(float *x, const uint8_t *holes, int bands, int rows,
                   int cols);

// align.c. Lines up the bands of x in place, with the shift and the cloudHeight
// of the tile. wv_unalign takes it back.
int wve_align(float *x, const wv_tile *tile);
// Finds the shift of every band and the height of the clouds in every block.
// *found is 0 when lining up the bands does not pay. noise is the one of
// log_cost.h.
int wve_find_shift(wv_tile *tile, int *found, const float *x, double noise);
// Finds the shifts again, now towards the references, which stay where they
// are. The heights are given. refPixels has refs planes.
int wve_find_shift_to_refs(wv_tile *tile, const uint16_t *refPixels,
                           const float *x, double noise);

// mix.c. The statistics of a variant, from its bands without their means, which
// are copied.
typedef struct wve_stats wve_stats;
int wve_stats_make(wve_stats **out, const float *signal, int bands,
                   int paddedRows, int paddedCols);
void wve_stats_free(wve_stats *stats);
// Chooses the matrices of a tile and sets components, classes, hasClassMix,
// mix, classMix and classMap, and the rotations that the header sends instead
// of the matrices. classes is how many class matrices to try, 0 for none.
// *found is 0 when so many classes cannot be told apart. The noise of the
// statistics is noiseFloor times the squared step.
int wve_choose_matrices(wv_tile *tile, wv_rotations *mix,
                        wv_rotations (*classMix)[WV_MAX_CLASSES], int *found,
                        wve_stats *stats, double step, int classes,
                        double noiseFloor);

// wave.c. planes of rows x cols samples to as many coefficients and back, never
// in place. The wavelet runs depths times.
int wve_wave(float *coef, const float *x, int planes, int rows, int cols,
             int depths);
// The same, and the low bands of half and of a quarter of the size, or NULL
int wve_wave_low(float *coef, float *half, float *quarter, const float *x,
                 int planes, int rows, int cols, int depths);
int wve_wave_back(float *x, const float *coef, int planes, int rows, int cols,
                  int depths);
// The transpose of wve_wave_back, but for the borders. It says how much an
// error of the samples asks of every coefficient.
int wve_wave_adjoint(float *coef, const float *x, int planes, int rows,
                     int cols, int depths);
// How far an error of 1 in a coefficient moves the samples, as the root of a
// sum of squares. gain[0] is for the low band and gain[i] for HL, LH and HH of
// the depths from the coarsest one.
void wve_wave_gains(double gain[WV_MAX_DEPTHS + 1][3], int depths);
// The 9/7 wavelet, only for the statistics. It is nearly orthonormal, so a mean
// square of its coefficients is one of the samples.
int wve_wave97(float *coef, const float *x, int planes, int rows, int cols,
               int depths);
int wve_wave97_back(float *x, const float *coef, int planes, int rows, int cols,
                    int depths);

// What a bit is worth in error, in squares of half a step. Another price gives
// other tiles, also right.
#define WVE_BIT_PRICE 0.35

// trellis.c. One sweep of the search of the levels over all the components.
// magnitudes are the absolute high coefficients in halves of a step, levels go
// in and come out, and quantizers gets the one of every level, 0 or 1.
size_t wve_trellis_work(const wv_tile *tile);
void wve_trellis(uint16_t *levels, uint8_t *quantizers, const float *magnitudes,
                 const wv_tile *tile, void *work);

// filter.c. Chooses the components that take the constant filter of depth 1 or
// 2 and filters them in samples. target has the units of samples. weight has a
// byte for every sample, 0 where the error does not count, or is NULL.
int wve_choose_constant_filters(int32_t *samples, const float *target,
                                const uint8_t *weight, wv_tile *tile,
                                int depth);
// Fits the filters of the full size, which the tile brings, and filters
// samples. Needs the scales of the tile. halfStep is half a step in units of
// samples.
int wve_fit_own_filters(int32_t *samples, const float *target, wv_tile *tile,
                        double halfStep);

// levels.c. The scale code of a subband with count levels, whose magnitudes add
// up to sum. It has two steps an octave, and 0 is for a subband without levels.
uint8_t wve_scale_of(uint64_t sum, size_t count);
// The context (bits 0 to 5) and the quantizer (bit 6) of every high level, as
// wv_levels_read gives them, undefined where the level is 0.
size_t wve_contexts_work(const wv_tile *tile);
void wve_contexts(uint8_t *contexts, const uint16_t *magnitudes,
                  const wv_tile *tile, void *work);
// Sets the scales of the tile, which the next function needs. WV_NO_FIT says
// that a level is not one that the decoder could give back.
int wve_set_scales(wv_tile *tile, const int32_t *levels);
// Writes the payload of the levels, the low band with them, signs and all.
int wve_levels_write(uint8_t *dst, size_t room, size_t *size,
                     const int32_t *levels, const wv_tile *tile);

// tile_header.c. Writes the header of a tile.
int wve_tile_header(uint8_t *dst, size_t room, size_t *size,
                    const wv_tile *tile, const wv_rotations *mix,
                    const wv_rotations (*classMix)[WV_MAX_CLASSES]);
// The first rows of the matrix that the decoder makes of some rotations, one
// row for every component
void wve_rotations_matrix(int32_t (*out)[WV_MAX_BANDS],
                          const wv_rotations *rotations, int bands,
                          int components);
// Bits that n numbers take in the header, and those of all the weights of the
// references
double wve_vector_cost(const int32_t *v, int n);
int wve_refs_cost(double *bits, const wv_tile *tile);

#endif // GEOZL_WAVELET_ENCODE_ENCODER_H
