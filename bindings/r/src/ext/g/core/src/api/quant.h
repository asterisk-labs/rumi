// The quantizers of a chain, whose grids depend on the samples of the tile.

#ifndef GEOZL_API_QUANT_H
#define GEOZL_API_QUANT_H

#include "geozl/chain.h"
#include "geozl/quant_linear_params.h"
#include "geozl/quant_log_params.h"
#include "geozl/quant_sqrt_params.h"

#include <stddef.h>
#include <stdint.h>

// numElts samples of a geozl_dtype. With skipValue set, the ones with the bits
// of value are holes that the quantizer will not see.
typedef struct {
  const void *src;
  size_t numElts;
  int dtype;
  int skipValue;
  uint64_t value;
} geozl_samples;

// The range of the samples that are numbers, 0 to 0 when there are none.
typedef struct {
  double lo;
  double hi;
  int anyNumber;
  int anyNan;
} geozl_range;

// The parameters that a frame carries for a quantizer.
typedef struct {
  int kind;
  union {
    quant_linear_params linear;
    quant_log_params log;
    quant_sqrt_params sqrt;
  } as;
} geozl_quant_params;

// These four return nonzero, with a message in err, when they refuse. The
// first one looks at the bound alone.
int geozl_quant_refused(const geozl_codec *quant, char *err, size_t errSize);

// Find the range of the samples. An infinity is refused, because no bound holds
// for it, and a NaN only sets a flag, because it goes to a mask.
int geozl_quant_scan(const geozl_samples *in, geozl_range *out, char *err,
                     size_t errSize);

// Fit a missing QuantSqrt model from rows of width samples. Leave other
// quantizers unchanged.
int geozl_quant_fit(geozl_codec *quant, const geozl_samples *in,
                    const geozl_range *range, size_t width, char *err,
                    size_t errSize);

// Cut the grid that holds the bound over the range.
int geozl_quant_resolve(const geozl_codec *quant, int dtype,
                        const geozl_range *range, geozl_quant_params *out,
                        char *err, size_t errSize);

// How far a sample can be from s and still come back as s, +inf when there is
// no limit.
double geozl_quant_reach(const geozl_codec *quant, double s);

#endif // GEOZL_API_QUANT_H
