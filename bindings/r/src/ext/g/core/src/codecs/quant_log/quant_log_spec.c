#include "quant_log_spec.h"

#include "quant_log_dtype.h"
#include "quant_log_half.h"
#include "quant_log_math.h"

#include "common/fail.h"

#include <math.h>
#include <string.h>

int quant_log_spec_refused(const quant_log_spec *sp, char *err,
                           size_t errSize) {
  if (!(sp->rel_err > 0.0 && sp->rel_err < 1.0))
    return geozl_fail(err, errSize,
                      "max_error must be above 0%% and below 100%%");
  return 0;
}

int quant_log_resolve(const quant_log_spec *sp, int dtype,
                      const quant_log_stats *sc, quant_log_params *out,
                      char *err, size_t errSize) {
  memset(out, 0, sizeof(*out));
  if (!QLOG_DTYPE_OK(dtype))
    return geozl_fail(err, errSize, "QuantLog does not support dtype %d",
                      dtype);
  if (!(sp->rel_err > 0.0))
    return geozl_fail(err, errSize, "max_error must be positive");

  const double b = sp->rel_err;
  // Integer streams hold the rounded reconstruction.
  const int values = dtype <= QLOG_LAST_INT;

  if (!sc->anyNegative)
    out->flags |= QUANT_LOG_FLAG_NONNEGATIVE;
  if (values)
    out->flags |= QUANT_LOG_FLAG_STORE_VALUES;

  const double slack = quant_log_slack(dtype, values);

  if (values) {
    // Two things stand between the sample and the reconstruction and each is a
    // ratio, so they multiply. The grid, and the rounding of the level to a whole
    // number. Split the budget evenly and each gets sqrt(1+b).
    //
    // Past 2^53 levels quant_log_value_top pins and the grid ends short of the
    // type, so a step that fine is refused with the rest.
    const double r = sqrt(1.0 + b);
    const double half =
        (log1p(r - 1.0) - log1p(slack * QLOG_LN2)) * QLOG_LOG2E - slack;
    if (!(half > 0.0) ||
        !(quant_log_value_span(dtype) / (2.0 * half) < GEOZL_F64_EXACT_INT))
      return geozl_fail(err, errSize,
                        "a max_error of %g%% is too fine for whole numbers",
                        b * 100.0);
    out->step = 2.0 * half;
    return 0;
  }

  // The index path adds the rounding when the level reaches the output width.
  const double eps = quant_log_eps(dtype);
  const double half =
      (log1p(b) - log1p(eps) - log1p(slack * QLOG_LN2)) * QLOG_LOG2E - slack;
  if (!(half > 0.0))
    return geozl_fail(
        err, errSize,
        "a max_error of %g%% is finer than samples of this type can hold, "
        "which is about %g%%",
        b * 100.0, (eps + slack * QLOG_LN2) * 100.0);
  out->step = 2.0 * half;

  // The whole type has to fit, since the grid never reads the tile and so cannot
  // be cut down to the range that happens to be present.
  if (quant_log_index_top(out->step, dtype) >= quant_log_stream_max(dtype))
    return geozl_fail(
        err, errSize,
        "a max_error of %g%% needs more steps than a sample of %zu bytes can "
        "count",
        b * 100.0, quant_log_width(dtype));
  return 0;
}

// Identical satisfies any bound, which is what carries zero and every sample the
// grid rebuilds exactly.
#define QLOG_VER(RA, RB)                                                       \
  do {                                                                         \
    for (size_t i = 0; i < nbElts; ++i) {                                      \
      const double x = (double)(RA), y = (double)(RB);                         \
      if (!isfinite(x) || x == y)                                              \
        continue;                                                              \
      const double a = fabs(x);                                                \
      if (a < nmin) {                                                          \
        ++skip;                                                                \
        continue;                                                              \
      }                                                                        \
      const double r = fabs(x - y) / (sp->rel_err * a);                        \
      if (r > w)                                                               \
        w = r;                                                                 \
    }                                                                          \
  } while (0)

int quant_log_verify(const void *src, const void *dec, const quant_log_spec *sp,
                     int dtype, size_t nbElts, double *worst, size_t *skipped) {
  double w = 0.0;
  size_t skip = 0;
  if (!QLOG_DTYPE_OK(dtype) || !(sp->rel_err > 0.0))
    return 1;
  const double nmin =
      dtype > QLOG_LAST_INT ? quant_log_normal_min(dtype) : 0.0;

  switch ((qlog_dtype)dtype) {
  case QLOG_U8:
    QLOG_VER(((const uint8_t *)src)[i], ((const uint8_t *)dec)[i]);
    break;
  case QLOG_U16:
    QLOG_VER(((const uint16_t *)src)[i], ((const uint16_t *)dec)[i]);
    break;
  case QLOG_U32:
    QLOG_VER(((const uint32_t *)src)[i], ((const uint32_t *)dec)[i]);
    break;
  case QLOG_U64:
    QLOG_VER(((const uint64_t *)src)[i], ((const uint64_t *)dec)[i]);
    break;
  case QLOG_I8:
    QLOG_VER(((const int8_t *)src)[i], ((const int8_t *)dec)[i]);
    break;
  case QLOG_I16:
    QLOG_VER(((const int16_t *)src)[i], ((const int16_t *)dec)[i]);
    break;
  case QLOG_I32:
    QLOG_VER(((const int32_t *)src)[i], ((const int32_t *)dec)[i]);
    break;
  case QLOG_I64:
    QLOG_VER(((const int64_t *)src)[i], ((const int64_t *)dec)[i]);
    break;
  case QLOG_F16:
    QLOG_VER(quant_log_half_to_float(((const uint16_t *)src)[i]),
             quant_log_half_to_float(((const uint16_t *)dec)[i]));
    break;
  case QLOG_F32:
    QLOG_VER(((const float *)src)[i], ((const float *)dec)[i]);
    break;
  default:
    QLOG_VER(((const double *)src)[i], ((const double *)dec)[i]);
    break;
  }

  if (worst != NULL)
    *worst = w;
  if (skipped != NULL)
    *skipped = skip;
  return 0;
}
