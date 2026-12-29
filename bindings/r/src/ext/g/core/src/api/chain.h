// The rules of a chain that need neither samples nor OpenZL.

#ifndef GEOZL_API_CHAIN_H
#define GEOZL_API_CHAIN_H

#include "geozl/chain.h"

#include <stddef.h>
#include <stdint.h>

// src has numElts samples of a geozl_dtype, the product of shape.
typedef struct {
  const void *src;
  size_t numElts;
  int dtype;
  const size_t *shape;
  size_t ndim;
} geozl_tile;

// How a predictor walks an axis. The sample before is width samples back, and
// the axis starts again in each of the planes.
typedef struct {
  uint32_t length;
  uint32_t width;
  uint32_t planes;
} geozl_axis;

static inline int geozl_codec_is_quant(int kind) {
  return kind >= GEOZL_CODEC_QUANT_LINEAR && kind <= GEOZL_CODEC_QUANT_SQRT;
}

static inline int geozl_codec_is_ending(int kind) {
  return (kind >= GEOZL_CODEC_CATEGORICAL && kind <= GEOZL_CODEC_WAVELET) ||
         kind >= GEOZL_OPENZL_ENTROPY;
}

// The name of a codec in every language, for messages. NULL for a kind that is
// not in the enum.
const char *geozl_codec_name(int kind);

int geozl_chain_is_lossy(const geozl_codec *chain, size_t length);

// Nonzero, with a message in err, for an axis that the tile does not have or
// that is too long.
int geozl_axis_refused(const geozl_codec *predictor, const geozl_tile *tile,
                       geozl_axis *out, char *err, size_t errSize);

#endif // GEOZL_API_CHAIN_H
