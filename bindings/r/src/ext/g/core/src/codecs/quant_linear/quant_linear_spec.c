#include "quant_linear_spec.h"

#include "quant_linear_dtype.h"
#include "quant_linear_half.h"

#include "common/fail.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

int quant_linear_spec_refused(const quant_linear_spec *sp, char *err,
                              size_t errSize) {
  if (!(sp->max_error > 0.0) || !isfinite(sp->max_error))
    return geozl_fail(err, errSize, "max_error must be a positive number");
  return 0;
}

int quant_linear_resolve(const quant_linear_spec *sp, int dtype,
                         const quant_linear_stats *sc, quant_linear_params *out,
                         char *err, size_t errSize) {
  memset(out, 0, sizeof(*out));
  if (!QL_DTYPE_OK(dtype))
    return geozl_fail(err, errSize, "QuantLinear does not support dtype %d",
                      dtype);
  const double maxAbs = sc->maxAbs;
  if (!sc->anyNegative)
    out->flags |= QUANT_LINEAR_FLAG_NONNEGATIVE;

  // Integers keep a whole step, so the grid never reads the raster.
  if (dtype <= QL_LAST_INT) {
    out->step = floor(2.0 * sp->max_error);
    if (!isfinite(out->step))
      return geozl_fail(err, errSize, "a max_error of %g is too large",
                        sp->max_error);
    if (!(out->step >= 1.0))
      out->step = 1.0; // a step of one is lossless, which is the floor
    // Integer division keeps |index| <= |sample|, including past 2^53.
    return 0;
  }

  // Two roundings, not one. The division inside nearbyint(x/step) can send q to
  // the neighbour the exact quotient would not have picked, which costs eps*|x|,
  // and storing q*step at the output width rounds again by eps*|x^|, or by half
  // the subnormal gap where that rounding is flat. See spec.md. This is also the
  // only thing on this path that reads the tile.
  out->step = 2.0 * (sp->max_error - 2.0 * quant_linear_eps(dtype) * maxAbs -
                     quant_linear_sub_eps(dtype));
  if (!isfinite(out->step))
    return geozl_fail(err, errSize, "a max_error of %g is too large",
                      sp->max_error);
  if (!(out->step >= DBL_MIN))
    return geozl_fail(
        err, errSize,
        "a max_error of %g is finer than a sample of this type can hold at %g",
        sp->max_error, maxAbs);
  if (maxAbs / out->step > quant_linear_stream_max(dtype))
    return geozl_fail(
        err, errSize,
        "a max_error of %g needs more steps than a sample of %zu bytes can "
        "count",
        sp->max_error, quant_linear_width(dtype));
  return 0;
}

// Worst error as a fraction of the declared bound, so at or under one holds. A
// non-finite source sample has no index and belongs to nodata.
#define QL_VER(RA, RB)                                                         \
  do {                                                                         \
    for (size_t i = 0; i < nbElts; ++i) {                                      \
      const double x = (double)(RA), y = (double)(RB);                         \
      if (!isfinite(x) || x == y)                                              \
        continue;                                                              \
      const double r = fabs(x - y) / sp->max_error;                            \
      if (r > w)                                                               \
        w = r;                                                                 \
    }                                                                          \
  } while (0)

// A double cannot hold a 64 bit sample, and converting two of them before the
// subtraction measures the gap between their roundings.
#define QL_VER_64(T)                                                           \
  do {                                                                         \
    const T *a = (const T *)src, *b = (const T *)dec;                          \
    for (size_t i = 0; i < nbElts; ++i) {                                      \
      const uint64_t d = a[i] > b[i] ? (uint64_t)a[i] - (uint64_t)b[i]         \
                                     : (uint64_t)b[i] - (uint64_t)a[i];        \
      const double r = (double)d / sp->max_error;                              \
      if (r > w)                                                               \
        w = r;                                                                 \
    }                                                                          \
  } while (0)

int quant_linear_verify(const void *src, const void *dec,
                        const quant_linear_spec *sp, int dtype, size_t nbElts,
                        double *worst) {
  double w = 0.0;
  if (src == NULL || dec == NULL || sp == NULL || !QL_DTYPE_OK(dtype) ||
      !(sp->max_error > 0.0))
    return 1;

  switch ((ql_dtype)dtype) {
  case QL_U8:
    QL_VER(((const uint8_t *)src)[i], ((const uint8_t *)dec)[i]);
    break;
  case QL_U16:
    QL_VER(((const uint16_t *)src)[i], ((const uint16_t *)dec)[i]);
    break;
  case QL_U32:
    QL_VER(((const uint32_t *)src)[i], ((const uint32_t *)dec)[i]);
    break;
  case QL_U64:
    QL_VER_64(uint64_t);
    break;
  case QL_I8:
    QL_VER(((const int8_t *)src)[i], ((const int8_t *)dec)[i]);
    break;
  case QL_I16:
    QL_VER(((const int16_t *)src)[i], ((const int16_t *)dec)[i]);
    break;
  case QL_I32:
    QL_VER(((const int32_t *)src)[i], ((const int32_t *)dec)[i]);
    break;
  case QL_I64:
    QL_VER_64(int64_t);
    break;
  case QL_F16:
    QL_VER(quant_linear_half_to_float(((const uint16_t *)src)[i]),
           quant_linear_half_to_float(((const uint16_t *)dec)[i]));
    break;
  case QL_F32:
    QL_VER(((const float *)src)[i], ((const float *)dec)[i]);
    break;
  default:
    QL_VER(((const double *)src)[i], ((const double *)dec)[i]);
    break;
  }

  if (worst != NULL)
    *worst = w;
  return 0;
}
