#include "quant.h"

#include "codecs/quant_linear/quant_linear_spec.h"
#include "codecs/quant_log/quant_log_spec.h"
#include "codecs/quant_sqrt/quant_sqrt_fit.h"
#include "codecs/quant_sqrt/quant_sqrt_spec.h"

#include "common/fail.h"
#include "common/half.h"
#include "geozl/dtype.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

// Every curve has a positive b.
static int lacks_curve(const geozl_codec *quant) {
  return quant->a == 0.0 && quant->b == 0.0;
}

int geozl_quant_refused(const geozl_codec *quant, char *err, size_t errSize) {
  switch (quant->kind) {
  case GEOZL_CODEC_QUANT_LINEAR: {
    const quant_linear_spec spec = {.max_error = quant->error};
    return quant_linear_spec_refused(&spec, err, errSize);
  }
  case GEOZL_CODEC_QUANT_LOG: {
    const quant_log_spec spec = {.rel_err = quant->error};
    return quant_log_spec_refused(&spec, err, errSize);
  }
  default: {
    const quant_sqrt_spec spec = {.k = quant->error,
                                  .a = quant->a,
                                  .b = lacks_curve(quant) ? 1.0 : quant->b};
    return quant_sqrt_spec_refused(&spec, err, errSize);
  }
  }
}

// Both comparisons are false for a NaN.
#define SCAN(T, U, VALUE)                                                      \
  do {                                                                         \
    const T *s = (const T *)in->src;                                           \
    for (size_t i = 0; i < in->numElts; ++i) {                                 \
      if (in->skipValue) {                                                     \
        U bits;                                                                \
        memcpy(&bits, &s[i], sizeof(bits));                                    \
        if (bits == (U)in->value)                                              \
          continue;                                                            \
      }                                                                        \
      const double v = (double)(VALUE);                                        \
      if (v < lo)                                                              \
        lo = v;                                                                \
      if (v > hi)                                                              \
        hi = v;                                                                \
      nan |= v != v;                                                           \
    }                                                                          \
  } while (0)

int geozl_quant_scan(const geozl_samples *in, geozl_range *out, char *err,
                     size_t errSize) {
  double lo = INFINITY;
  double hi = -INFINITY;
  int nan = 0;
  switch (in->dtype) {
  case GEOZL_DT_U8:
    SCAN(uint8_t, uint8_t, s[i]);
    break;
  case GEOZL_DT_U16:
    SCAN(uint16_t, uint16_t, s[i]);
    break;
  case GEOZL_DT_U32:
    SCAN(uint32_t, uint32_t, s[i]);
    break;
  case GEOZL_DT_U64:
    SCAN(uint64_t, uint64_t, s[i]);
    break;
  case GEOZL_DT_I8:
    SCAN(int8_t, uint8_t, s[i]);
    break;
  case GEOZL_DT_I16:
    SCAN(int16_t, uint16_t, s[i]);
    break;
  case GEOZL_DT_I32:
    SCAN(int32_t, uint32_t, s[i]);
    break;
  case GEOZL_DT_I64:
    SCAN(int64_t, uint64_t, s[i]);
    break;
  case GEOZL_DT_F16:
    SCAN(uint16_t, uint16_t, geozl_half_to_float(s[i]));
    break;
  case GEOZL_DT_F32:
    SCAN(float, uint32_t, s[i]);
    break;
  default:
    SCAN(double, uint64_t, s[i]);
    break;
  }

  out->anyNan = nan;
  out->anyNumber = lo <= hi;
  out->lo = out->anyNumber ? lo : 0.0;
  out->hi = out->anyNumber ? hi : 0.0;
  if (isinf(out->lo) || isinf(out->hi))
    return geozl_fail(
        err, errSize,
        "the tile has an infinity, and a quantizer cannot keep it. "
        "Mark it with Nodata or replace it");
  return 0;
}

#undef SCAN

int geozl_quant_fit(geozl_codec *quant, const geozl_samples *in,
                    const geozl_range *range, size_t width, char *err,
                    size_t errSize) {
  if (quant->kind != GEOZL_CODEC_QUANT_SQRT || !lacks_curve(quant))
    return 0;
  if (!range->anyNumber) {
    quant->b = 1.0; // any curve holds for no samples
    return 0;
  }
  if (width == 0 || in->numElts % width != 0)
    return geozl_fail(err, errSize,
                      "%zu samples do not divide into rows of %zu", in->numElts,
                      width);
  quant_sqrt_noise noise;
  char why[160];
  if (quant_sqrt_fit(in->src, in->dtype, width, in->numElts / width,
                     in->skipValue, in->value, &noise, why, sizeof(why)) != 0)
    return geozl_fail(err, errSize,
                      "QuantSqrt could not fit a and b to this tile, because "
                      "%s. Give it both",
                      why);
  quant->a = noise.a;
  quant->b = noise.b;
  return 0;
}

int geozl_quant_resolve(const geozl_codec *quant, int dtype,
                        const geozl_range *range, geozl_quant_params *out,
                        char *err, size_t errSize) {
  const double maxAbs = fmax(fabs(range->lo), fabs(range->hi));
  const int anyNegative = range->lo < 0.0;
  out->kind = quant->kind;
  switch (quant->kind) {
  case GEOZL_CODEC_QUANT_LINEAR: {
    const quant_linear_spec spec = {.max_error = quant->error};
    const quant_linear_stats stats = {.maxAbs = maxAbs,
                                      .anyNegative = anyNegative};
    return quant_linear_resolve(&spec, dtype, &stats, &out->as.linear, err,
                                errSize);
  }
  case GEOZL_CODEC_QUANT_LOG: {
    const quant_log_spec spec = {.rel_err = quant->error};
    const quant_log_stats stats = {.maxAbs = maxAbs,
                                   .anyNegative = anyNegative};
    return quant_log_resolve(&spec, dtype, &stats, &out->as.log, err, errSize);
  }
  default: {
    const quant_sqrt_spec spec = {
        .k = quant->error, .a = quant->a, .b = quant->b};
    const quant_sqrt_stats stats = {
        .lo = range->lo, .hi = range->hi, .anyNegative = anyNegative};
    return quant_sqrt_resolve(&spec, dtype, &stats, &out->as.sqrt, err,
                              errSize);
  }
  }
}

double geozl_quant_reach(const geozl_codec *quant, double s) {
  switch (quant->kind) {
  case GEOZL_CODEC_QUANT_LINEAR:
    return quant->error;
  case GEOZL_CODEC_QUANT_LOG: {
    // The farther root of |x - s| = p|x|.
    const double p = quant->error;
    return isfinite(s) ? p * fabs(s) / (1.0 - p) : INFINITY;
  }
  default: {
    // The larger root of t^2 = k^2(a + b(s + t)). The lower side is shorter.
    if (!isfinite(s))
      return INFINITY;
    const double k2 = quant->error * quant->error;
    const double disc =
        k2 * k2 * quant->b * quant->b + 4.0 * k2 * (quant->a + quant->b * s);
    return disc < 0.0 ? 0.0 : 0.5 * (k2 * quant->b + sqrt(disc));
  }
  }
}
