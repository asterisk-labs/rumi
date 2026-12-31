#include "quant_sqrt_spec.h"

#include "quant_sqrt_check.h"
#include "quant_sqrt_dtype.h"
#include "quant_sqrt_half.h"

#include "common/fail.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

// Terms a reconstruction picks up when the decoder rebuilds in float rather than
// double. The step rounds, the index converts, the product rounds, the square
// doubles that, the subtraction rounds again. Eight is a loose count, measured
// worst is near a third of it.
#define QSQ_F32_TERMS 8.0

// Share of the budget the float path may give up before the double path wins.
#define QSQ_F32_SHARE 0.25

// Half ulps the quotient that finds the level picks up, which moves the boundary
// between two levels and costs the step eta*u. Six covers the add, the square,
// the reciprocal, the product and the two the root sits between; measured worst
// is near a third of that. Leaving it out lets an f64 grid run 1.40x over its
// declared bound.
#define QSQ_INDEX_TERMS 3.0

// Allow for rounding when finding and rebuilding an integer sample.
#define QSQ_INT_TERMS (2.0 * QSQ_INDEX_TERMS)

// Cap the rounding charge at one quarter of `c`.
#define QSQ_INT_SHARE 0.25

int quant_sqrt_spec_refused(const quant_sqrt_spec *sp, char *err,
                            size_t errSize) {
  if (!(sp->k > 0.0) || !isfinite(sp->k))
    return geozl_fail(err, errSize, "max_error must be a positive number");
  if (!(sp->a >= 0.0) || !isfinite(sp->a))
    return geozl_fail(err, errSize, "a must be 0 or a positive number");
  // With b at 0 the noise does not grow with the signal, a flat curve.
  if (!(sp->b > 0.0) || !isfinite(sp->b))
    return geozl_fail(err, errSize, "b must be a positive number");
  return 0;
}

// Signed x. The variance grows with the signal, not with its magnitude, and
// folding the curve at zero reports a bound the grid was never cut against.
double quant_sqrt_bound(const quant_sqrt_spec *sp, double x) {
  const double v = sp->a + sp->b * x;
  return v > 0.0 ? sp->k * sqrt(v) : 0.0;
}

// What rounding a stored reconstruction costs against the bound where the sample
// sits. Grows with x above zero, and runs away as x falls toward -offset where
// the bound goes to zero and the rounding does not, so both ends get measured.
// Zero is exact in every type this codec writes.
static double store_charge(double x, double offset) {
  if (x == 0.0)
    return 0.0;
  const double u = sqrt(x + offset);
  return u > 0.0 ? fabs(x) / u : INFINITY;
}

int quant_sqrt_resolve(const quant_sqrt_spec *sp, int dtype,
                       const quant_sqrt_stats *sc, quant_sqrt_params *out,
                       char *err, size_t errSize) {
  memset(out, 0, sizeof(*out));
  if (!QSQ_DTYPE_OK(dtype))
    return geozl_fail(err, errSize, "QuantSqrt does not support dtype %d",
                      dtype);
  if (quant_sqrt_spec_refused(sp, err, errSize))
    return 1;

  // k*sqrt(a + b*x) is k*sqrt(b) * sqrt(x + a/b), so the whole curve is two
  // numbers and those two are what the header carries.
  const double c = sp->k * sqrt(sp->b);
  const double offset = sp->a / sp->b;
  if (!isfinite(c) || !(c > 0.0) || !isfinite(offset) || !(offset >= 0.0))
    return geozl_fail(
        err, errSize,
        "a max_error of %g with a=%g and b=%g is out of the range of a double",
        sp->k, sp->a, sp->b);
  out->offset = offset;

  // Nothing below -offset has a bound, since the model puts the variance there
  // at or under zero.
  if (sc->lo < -offset)
    return geozl_fail(
        err, errSize,
        "QuantSqrt takes samples from -a/b up, which is %g, and this tile "
        "reaches %g",
        -offset, sc->lo);
  if (!sc->anyNegative)
    out->flags |= QUANT_SQRT_FLAG_NONNEGATIVE;

  const double maxAbs = fmax(fabs(sc->lo), fabs(sc->hi));
  const double u = sqrt(maxAbs + offset);

  if (dtype <= QSQ_LAST_INT) {
    // Half the budget to the grid and half to rounding the level to a whole
    // number, which meet exactly at sqrt(x+offset) = 1/(2*step).
    //
    // A bound below one requires the original integer. Leave room in the grid
    // for rounding where the bound reaches one and near negative samples. Past
    // the cap the check below refuses those negative samples instead.
    //
    // Nothing here reads the raster, on purpose. Two tiles of one product have to
    // land on the same grid or the same value encodes differently in each.
    const double ulp = QSQ_INT_TERMS * DBL_EPSILON;
    double reach = fmin(1.0 / (c * c), quant_sqrt_value_hi(dtype) + offset);
    if (dtype >= QSQ_I8 && ulp * offset <= QSQ_INT_SHARE)
      reach = fmax(reach, offset);
    out->step = (0.5 - fmin(ulp * reach, QSQ_INT_SHARE)) * c;
    if (!quant_sqrt_params_ok(out, dtype))
      return geozl_fail(err, errSize, "a max_error of %g is too small", sp->k);

    // Reject a grid if rounding can exceed the bound at the lowest sample.
    const double loBound = c * sqrt(sc->lo + offset);
    if (sc->anyNegative &&
        ulp * offset > fmax(QSQ_INT_SHARE, 0.5 * (loBound - 1.0)))
      return geozl_fail(
          err, errSize,
          "a max_error of %g is finer than samples of this type between %g and "
          "%g can hold",
          sp->k, sc->lo, sc->hi);

    // Refuse grids whose index arithmetic cannot resolve every level.
    const double levels = 0.5 / (QSQ_INDEX_TERMS * DBL_EPSILON);
    if (!(u / out->step < levels))
      return geozl_fail(
          err, errSize,
          "a max_error of %g needs %g steps on this tile, and at most %g can be "
          "told apart",
          sp->k, u / out->step, levels);

    // Fall back to reconstructions when the largest index does not fit.
    const double uTop = sqrt(fmax(sc->hi, -offset) + offset);
    if (!(uTop / out->step < quant_sqrt_stream_max(dtype)))
      out->flags |= QUANT_SQRT_FLAG_STORE_VALUES;
    return 0;
  }

  // The floating-point path, where the step reads the raster anyway, so both
  // charges land on it rather than becoming a refusal the way the integer path
  // does it.
  const double eps = quant_sqrt_eps(dtype);
  const double chargeWide =
      eps * fmax(store_charge(sc->lo, offset), store_charge(sc->hi, offset));
  const double chargeIndex = QSQ_INDEX_TERMS * DBL_EPSILON * u;

  double charge = chargeWide;
  if (dtype == QSQ_F16) {
    // The decoder always rebuilds f16 in float, and at this eps the rounding to
    // half is read at a reconstruction up to c*u from the sample.
    charge += eps * c + QSQ_F32_TERMS * quant_sqrt_eps(QSQ_F32) * u;
  } else if (dtype == QSQ_F32) {
    // Below zero offset is larger than u^2 by |x|, and binary32 rounds it before
    // the subtraction, so the error stays while the bound shrinks toward -offset.
    // At -offset itself the bound is zero, so the charge reads the next float up.
    const double loBound = sc->lo > -offset
                               ? sc->lo
                               : (double)nextafterf((float)sc->lo, INFINITY);
    const double below =
        sc->lo < 0.0 ? 2.0 * eps * (store_charge(loBound, offset) + c) : 0.0;
    const double chargeNarrow = QSQ_F32_TERMS * eps * u + below;
    if (chargeNarrow <= QSQ_F32_SHARE * c) {
      charge = chargeNarrow;
      out->flags |= QUANT_SQRT_FLAG_DECODE_F32;
    }
  }

  out->step = c - charge - chargeIndex;
  if (!(out->step > 0.0))
    return geozl_fail(
        err, errSize,
        "a max_error of %g is finer than samples of this type between %g and "
        "%g can hold",
        sp->k, sc->lo, sc->hi);
  if (!quant_sqrt_params_ok(out, dtype))
    return geozl_fail(err, errSize, "a max_error of %g is too small", sp->k);

  const double q = u / out->step;
  if (!(q < quant_sqrt_stream_max(dtype)))
    return geozl_fail(
        err, errSize,
        "a max_error of %g needs more steps than a sample of %zu bytes can "
        "count",
        sp->k, quant_sqrt_width(dtype));
  return 0;
}

// An exact sample satisfies any bound and is skipped.
#define QSQ_VER(RA, RB)                                                        \
  do {                                                                         \
    for (size_t i = 0; i < nbElts; ++i) {                                      \
      const double x = (double)(RA), y = (double)(RB);                         \
      if (!isfinite(x) || x == y)                                              \
        continue;                                                              \
      const double v = sp->a + sp->b * x;                                      \
      if (!(v > 0.0))                                                          \
        continue;                                                              \
      const double r = fabs(x - y) / (sp->k * sqrt(v));                        \
      if (r > w)                                                               \
        w = r;                                                                 \
    }                                                                          \
  } while (0)

int quant_sqrt_verify(const void *src, const void *dec,
                      const quant_sqrt_spec *sp, int dtype, size_t nbElts,
                      double *worst) {
  double w = 0.0;
  if (!QSQ_DTYPE_OK(dtype) || quant_sqrt_spec_refused(sp, NULL, 0))
    return 1;

  switch ((qsq_dtype)dtype) {
  case QSQ_U8:
    QSQ_VER(((const uint8_t *)src)[i], ((const uint8_t *)dec)[i]);
    break;
  case QSQ_U16:
    QSQ_VER(((const uint16_t *)src)[i], ((const uint16_t *)dec)[i]);
    break;
  case QSQ_U32:
    QSQ_VER(((const uint32_t *)src)[i], ((const uint32_t *)dec)[i]);
    break;
  case QSQ_U64:
    QSQ_VER(((const uint64_t *)src)[i], ((const uint64_t *)dec)[i]);
    break;
  case QSQ_I8:
    QSQ_VER(((const int8_t *)src)[i], ((const int8_t *)dec)[i]);
    break;
  case QSQ_I16:
    QSQ_VER(((const int16_t *)src)[i], ((const int16_t *)dec)[i]);
    break;
  case QSQ_I32:
    QSQ_VER(((const int32_t *)src)[i], ((const int32_t *)dec)[i]);
    break;
  case QSQ_I64:
    QSQ_VER(((const int64_t *)src)[i], ((const int64_t *)dec)[i]);
    break;
  case QSQ_F16:
    QSQ_VER(quant_sqrt_half_to_float(((const uint16_t *)src)[i]),
            quant_sqrt_half_to_float(((const uint16_t *)dec)[i]));
    break;
  case QSQ_F32:
    QSQ_VER(((const float *)src)[i], ((const float *)dec)[i]);
    break;
  default:
    QSQ_VER(((const double *)src)[i], ((const double *)dec)[i]);
    break;
  }

  if (worst != NULL)
    *worst = w;
  return 0;
}
