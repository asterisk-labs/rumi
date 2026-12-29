// A tile from its bytes to its pixels. wv_decode runs these steps.
//
//   tile_header.c   what the tile says of itself
//   levels.c        the levels, and the context of each one
//   synth.c         levels to components, from the largest depth to full size
//   predict.c       what the references say of every band
//   mix.c           components to bands, plus the prediction, shifted back
//
// The mask is not one of them. A pixel without data keeps the value that the
// encoder gave it, because it may predict a tile of another group. When every
// tile is there, decode_wavelet_kernel.c asks wv_holes which pixels they are.

#include "tile.h"

#include <string.h>

// Values in all the planes of a tile, with the padding
static size_t count_values(const wv_tile *tile) {
  return (size_t)tile->bands * (size_t)tile->paddedRows *
         (size_t)tile->paddedCols;
}

// The tile of that size that needs most memory in every step
static void set_largest(wv_tile *tile, int bands, int rows, int cols) {
  memset(tile, 0, sizeof(*tile));
  tile->bands = tile->components = bands;
  tile->rows = rows;
  tile->cols = cols;
  tile->paddedRows = (rows + 63) / 64 * 64;
  tile->paddedCols = (cols + 63) / 64 * 64;
  tile->depths = wv_max_depths(tile->paddedRows, tile->paddedCols);
  tile->aligned = 1;
  memset(tile->cloudHeight, WV_MAX_CLOUD_HEIGHT, sizeof(tile->cloudHeight));
  for (int b = 0; b < bands; ++b)
    tile->shift[b][0] = tile->shift[b][1] = WV_MAX_SHIFT;
}

// The work memory has four pieces, for a tile of n values.
//
//   n int32   samples, first the components and then the bands
//   n int32   levels, which become coefficients in place, then the prediction
//   n bytes   contexts
//   the rest  for one step at a time, as much as the largest one takes
size_t wv_decode_work(int bands, int rows, int cols) {
  wv_tile tile;
  set_largest(&tile, bands, rows, cols);
  const size_t n = count_values(&tile);
  return WV_ALIGN + 2 * n * sizeof(int32_t) + WV_ROUND_UP(n) +
         wv_max_size(wv_max_size(wv_levels_work(&tile), wv_synth_work(&tile)),
                     wv_max_size(wv_render_work(&tile), wv_predict_work()));
}

int wv_decode(const wv_view *dst, int bands, int rows, int cols,
              const wv_ref *ref, int refs, const uint8_t *src, size_t size,
              void *work) {
  wv_tile tile;
  size_t pos = 0;
  int status =
      wv_tile_header_read(&tile, bands, rows, cols, refs, src, size, &pos);
  if (status != WV_OK)
    return status;
  const size_t n = count_values(&tile);
  int32_t *samples = wv_aligned(work), *levels = samples + n;
  int32_t *prediction = tile.window ? levels : NULL;
  uint8_t *contexts = (uint8_t *)(levels + n);
  void *rest = contexts + WV_ROUND_UP(n);
  pos += tile.maskBytes;
  status = wv_levels_read(levels, contexts, &tile, src + pos, size - pos, rest);
  if (status != WV_OK)
    return status;
  wv_synth(samples, levels, contexts, &tile, rest);
  if (prediction != NULL)
    wv_predict(prediction, &tile, ref, rest);
  wv_render(dst, samples, &tile, prediction, rest);
  return WV_OK;
}

int wv_holes(uint8_t *hole, int *some, int bands, int rows, int cols, int refs,
             const uint8_t *src, size_t size) {
  wv_tile tile;
  size_t pos = 0;
  const int status =
      wv_tile_header_read(&tile, bands, rows, cols, refs, src, size, &pos);
  *some = status == WV_OK && tile.maskBytes > 0;
  return *some
             ? wv_mask_read(hole, bands, rows, cols, src + pos, tile.maskBytes)
             : status;
}
