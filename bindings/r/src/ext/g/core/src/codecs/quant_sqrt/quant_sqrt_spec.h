#ifndef GEOZL_CODECS_QUANT_SQRT_SPEC_H
#define GEOZL_CODECS_QUANT_SQRT_SPEC_H

#include "geozl/quant_sqrt_params.h"

#include <stddef.h>

// Nonzero, with a message in err, unless k and b are positive, a is not
// negative and all are finite.
int quant_sqrt_spec_refused(const quant_sqrt_spec *sp, char *err,
                            size_t errSize);

// Find the grid that keeps the bound on samples with these stats.
int quant_sqrt_resolve(const quant_sqrt_spec *sp, int dtype,
                       const quant_sqrt_stats *sc, quant_sqrt_params *out,
                       char *err, size_t errSize);

// Return the absolute error bound at x.
double quant_sqrt_bound(const quant_sqrt_spec *sp, double x);

// Verify the error bound. worst <= 1 means the bound holds.
int quant_sqrt_verify(const void *src, const void *dec,
                      const quant_sqrt_spec *sp, int dtype, size_t nbElts,
                      double *worst);

#endif // GEOZL_CODECS_QUANT_SQRT_SPEC_H
