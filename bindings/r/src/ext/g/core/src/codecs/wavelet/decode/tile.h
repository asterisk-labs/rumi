// The decoder of a tile. This header has what a tile says of itself, wv_tile,
// and the functions that turn its bytes into pixels, in the order in which
// tile.c calls them and under the name of their file.
//
// All of it works in integers, so every machine gives the same pixels. An array
// of planes holds them one after the other, each of them row by row. Work
// memory may come with any alignment and holds nothing between two calls.

#ifndef GEOZL_WAVELET_DECODE_TILE_H
#define GEOZL_WAVELET_DECODE_TILE_H

#include "helpers.h"

#define WV_MAX_BANDS 8          // planes of a group
#define WV_MAX_REFS 16          // references of a tile
#define WV_MAX_WINDOW_PIXELS 25 // of a reference that predict one pixel, 5 x 5
#define WV_REF_WEIGHT_BITS 9    // a prediction weight is in 2^-9
#define WV_MAX_REPEAT 6         // values a pixel repeats, along a side
#define WV_MAX_DEPTHS 7
#define WV_MAX_SUBBANDS (1 + 3 * WV_MAX_DEPTHS) // with the low band
#define WV_MAX_CLASSES 8
#define WV_MAX_CLOUD_HEIGHT 7
#define WV_MAX_SHIFT 1023        // of a band, see shift in wv_tile
#define WV_MAX_TILE_SIDE 512     // pixels
#define WV_MAX_MEAN (1 << 18)    // of a band, as wv_tile has it
#define WV_MAX_REF_WEIGHTS 32767 // magnitudes of all the weights of a band
#define WV_FILTER_TAPS 33        // 24 for the component, 3 for each of 3 others
#define WV_STRIP_COLS 128        // columns that have a payload of their own

// What the functions return
enum {
  WV_OK = 0,
  WV_CORRUPT = 1, // the bytes are not a tile
  WV_MEMORY = 2,
  WV_ARGUMENT = 3,
  WV_NO_FIT = 4 // only from the encoder, a tile that has to be stored
};

// The filter of a component at depth 0. Its taps come in the tile, one set for
// all the samples or one for each of the 8 activities.
enum { WV_FILTER_NONE, WV_FILTER_ONE, WV_FILTER_BY_ACTIVITY, WV_FILTER_KINDS };

// All that a tile says before its levels. The bands, rows, cols and refs come
// from the layout of the tensor and the rest from the header of the tile.
// wv_tile_header_read checks every field, so the other files trust them.
typedef struct {
  int bands;                  // planes of the group, 1 to 8
  int rows, cols;             // pixels, 1 to 512
  int refs;                   // references that may predict it, 0 to 16
  int paddedRows, paddedCols; // rows and cols up to a multiple of 64
  int depths;                 // times that the wavelet halved it, 1 to 7
  int aligned;                // 1 when the bands were shifted, see shift
  // A pixel is predicted from window x window pixels of every reference. It is
  // 1, 3 or 5, and 0 without a prediction.
  int window;
  // The step of the quantizer is 2^(stepIndex / 1024 - 3), 1 is a pixel value
  int stepIndex;
  size_t maskBytes;       // size of the mask of holes, 0 when there is none
  int minPixel, maxPixel; // decoded pixels stay in these, 1 to 65535
  int components;         // 1 to bands
  int classes;            // of the cells of 16 x 16 pixels, 1 to 8
  int hasClassMix;        // 1 when classMix is there, then components == bands
  // The mean of every band, in units of 2^wv_mean_shift() samples
  int32_t mean[WV_MAX_BANDS];
  // [component][band] in 2^-14. A band is the sum of the components by these.
  int32_t mix[WV_MAX_BANDS][WV_MAX_BANDS];
  // [0 for depths 1 and 2, 1 for depth 0][class][coded component][component]
  // in 2^-14
  int32_t classMix[2][WV_MAX_CLASSES][WV_MAX_BANDS][WV_MAX_BANDS];
  // [depth][component]. Depth 0 has one of the kinds above. Depths 1 and 2 have
  // 1 when the component takes the filter of the fitted tables, or else 0.
  uint8_t filterKind[3][WV_MAX_BANDS];
  int crossPlanes; // other components that a filter of depth 0 sees, 0 to 3
  // [component][activity] in 2^-8, for the filters of depth 0
  int8_t filterTaps[WV_MAX_BANDS][8][WV_FILTER_TAPS];
  // [band], how many rows and how many columns. shift times the height of the
  // clouds is in 1/256 pixel.
  int32_t shift[WV_MAX_BANDS][2];
  // [band], then reference by reference the window row by row, in 2^-9
  int32_t refWeights[WV_MAX_BANDS][WV_MAX_REFS * WV_MAX_WINDOW_PIXELS];
  // How large the levels are, two codes an octave. 0 is a subband without any.
  uint8_t scale[WV_MAX_BANDS][WV_MAX_SUBBANDS];
  // The class of every cell of 16 x 16 pixels, paddedRows / 16 rows of
  // paddedCols / 16
  uint8_t classMap[(WV_MAX_TILE_SIDE / 16) * (WV_MAX_TILE_SIDE / 16)];
  // The height of the clouds in every block of 64 x 64 pixels, 0 to 7,
  // paddedRows / 64 rows of paddedCols / 64
  uint8_t cloudHeight[(WV_MAX_TILE_SIDE / 64) * (WV_MAX_TILE_SIDE / 64)];
} wv_tile;

// A matrix with orthonormal rows, written as rotations of two columns at a
// time. angle[k][i] turns the columns k and k + 1 + i, in units of 2^-bits[k]
// quarter turns. bits is 2 to 11, or 0 when row k has no rotations.
typedef struct {
  int bits[WV_MAX_BANDS];
  int32_t angle[WV_MAX_BANDS][WV_MAX_BANDS];
} wv_rotations;

// tile_header.c

// Reads the header. bands, rows, cols and refs are those of the layout. *pos
// becomes the byte after it, where the mask begins, or the levels without one.
int wv_tile_header_read(wv_tile *tile, int bands, int rows, int cols, int refs,
                        const uint8_t *src, size_t size, size_t *pos);
// How often the wavelet may halve a tile of that size
int wv_max_depths(int paddedRows, int paddedCols);
int wv_has_levels(const wv_tile *tile, int component);

// Filters run at depths 0 to 2, where a side has 32 samples or more
static inline int wv_has_filter(const wv_tile *tile, int depth) {
  return depth < 3 && depth < tile->depths && tile->paddedRows >> depth >= 32 &&
         tile->paddedCols >> depth >= 32;
}

// Sets of taps that a filter of depth 0 brings
static inline int wv_filter_activities(int kind) {
  return kind == WV_FILTER_NONE ? 0 : kind == WV_FILTER_ONE ? 1 : 8;
}

// mask.c

// Finds the holes. hole gets bands planes of rows x cols, 1 without data.
int wv_mask_read(uint8_t *hole, int bands, int rows, int cols,
                 const uint8_t *src, size_t size);

// levels.c

// Reads the levels of every component. src has four bytes for each strip and
// then their payloads, size is all of it.
//
// levels and contexts get components * paddedRows * paddedCols entries. The low
// bands of all the components come first, and then, from the largest depth to
// depth 0, the HL of all of them, the LH and the HH. A context goes with every
// level outside the low band that is not 0, in bits 0 to 5, and its quantizer
// in bit 6, see wv_next_state in levels.h. The others are undefined.
size_t wv_levels_work(const wv_tile *tile);
int wv_levels_read(int32_t *levels, uint8_t *contexts, const wv_tile *tile,
                   const uint8_t *src, size_t size, void *work);

// synth.c

// From here to the pixels a value is a sample, an integer with this many bits
// after the point. It is negative for the largest steps, up to -3.
static inline int wv_pixel_shift(const wv_tile *tile) {
  return 12 - (tile->stepIndex >> 10);
}
// The mean of a band is in units of 2^this samples
static inline int wv_mean_shift(const wv_tile *tile) {
  return tile->stepIndex >> 10 < 4 ? 11 - (tile->stepIndex >> 10) : 7;
}

// From levels to components, planes of paddedRows x paddedCols samples. The
// levels are lost.
size_t wv_synth_work(const wv_tile *tile);
void wv_synth(int32_t *samples, int32_t *levels, const uint8_t *contexts,
              const wv_tile *tile, void *work);

// predict.c

// A reference, a plane of the tensor that is already decoded. The pixels of the
// tile are ratio times larger than its own.
typedef struct {
  int plane;              // which one of the tensor
  const uint16_t *pixels; // its first value
  size_t stride;          // values from a row of the tensor to the next one
  int rows, cols;         // pixels of the band, on its own grid
  int repeat;             // a pixel fills repeat x repeat values of the tensor
  int offset[2];          // rows and columns of values cut from the first pixel
  int ratio;              // 1 to 6
  int center[2]; // rows and columns, from the center of its first pixel to that
                 // of the first pixel of the tile, in halves of its pixels
} wv_ref;

// Brings a reference to the grid of the tile, rows x cols pixels, with stride
// values from a row of out to the next one. Each pixel is a mean with the
// weights of a triangle as wide as two pixels of the tile.
size_t wv_predict_work(void); // for this function and the next one
void wv_ref_reduce(uint16_t *out, size_t stride, int rows, int cols,
                   const wv_ref *ref, void *work);
// What the references say of every band, planes of paddedRows x paddedCols
// pixels. ref has tile->refs of them.
void wv_predict(int32_t *prediction, const wv_tile *tile, const wv_ref *ref,
                void *work);

// mix.c

// Where the bands of a tile go, the first value of each one in the tensor
typedef struct {
  uint16_t *band[WV_MAX_BANDS];
  size_t stride; // values from a row to the next one
} wv_view;

// Components to pixels, in one pass over the tile. The samples are lost.
// prediction has planes of paddedRows x paddedCols pixels, or is NULL.
void wv_render(const wv_view *dst, int32_t *samples, const wv_tile *tile,
               const int32_t *prediction, void *work);
size_t wv_render_work(const wv_tile *tile);
// Two steps of it for the encoder, which measures the error of the samples.
// Components to bands that are still shifted, with the mean and the prediction
void wv_mix(int32_t *samples, const wv_tile *tile, const int32_t *prediction);
// Shifts the bands back, with the work of wv_render
void wv_unalign(int32_t *samples, const wv_tile *tile, void *work);

// tile.c

// Decodes a tile. The work is enough for any tile of that size or smaller. A
// hole gets the value that the encoder gave it, which the tiles that this one
// predicts need.
size_t wv_decode_work(int bands, int rows, int cols);
int wv_decode(const wv_view *dst, int bands, int rows, int cols,
              const wv_ref *ref, int refs, const uint8_t *src, size_t size,
              void *work);
// Finds the holes of a tile, to put a 0 there at the end. When *some is not 0,
// hole has bands planes of rows x cols, 1 without data.
int wv_holes(uint8_t *hole, int *some, int bands, int rows, int cols, int refs,
             const uint8_t *src, size_t size);

#endif // GEOZL_WAVELET_DECODE_TILE_H
