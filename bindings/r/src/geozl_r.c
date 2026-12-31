#define R_NO_REMAP
#include <R.h>
#include <Rinternals.h>

#include "rumi/rumi.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

void rumi_r_raise(rumi_status status, const char *message);

// A bad argument, without a call, as stop(call. = FALSE) gives in the R code.
// The texts mirror the geozl R package.
#define bad(...) Rf_errorcall(R_NilValue, __VA_ARGS__)

static void fail(rumi_status status) {
  if (status == RUMI_OK)
    return;
  const char *message = rumi_last_error();
  char copy[1024];
  snprintf(copy, sizeof copy, "%s",
           message == NULL ? "librumi failed" : message);
  rumi_r_raise(status, copy);
}

// The R code resolves names and aliases, so only a canonical name arrives.
static const rumi_dtype_info *dtype_arg(SEXP s) {
  if (!Rf_isString(s) || XLENGTH(s) != 1 || STRING_ELT(s, 0) == NA_STRING)
    bad("`dtype` must be a single string");
  const char *name = Rf_translateCharUTF8(STRING_ELT(s, 0));
  const rumi_dtype_info *registry = NULL;
  size_t count = rumi_dtype_registry(&registry);
  for (size_t i = 0; i < count; ++i)
    if (strcmp(registry[i].name, name) == 0)
      return registry + i;
  bad("unknown dtype \"%s\"", name);
}

// Storage bytes per sample, named by every Rumi sample type.
SEXP rumi_r_dtype_sizes(void) {
  const rumi_dtype_info *registry = NULL;
  size_t count = rumi_dtype_registry(&registry);
  SEXP out = PROTECT(Rf_allocVector(INTSXP, (R_xlen_t)count));
  SEXP names = PROTECT(Rf_allocVector(STRSXP, (R_xlen_t)count));
  for (size_t i = 0; i < count; ++i) {
    INTEGER(out)[i] = (int)registry[i].storage_bytes;
    SET_STRING_ELT(names, (R_xlen_t)i, Rf_mkChar(registry[i].name));
  }
  Rf_setAttrib(out, R_NamesSymbol, names);
  UNPROTECT(2);
  return out;
}

static int is_int_type(rumi_dtype d) {
  return d >= RUMI_DT_UINT8 && d <= RUMI_DT_INT64;
}

static int packs(rumi_dtype d) {
  return is_int_type(d) || d == RUMI_DT_FLOAT16 || d == RUMI_DT_FLOAT32 ||
         d == RUMI_DT_FLOAT64 || d == RUMI_DT_BOOL;
}

// Exclusive upper bounds avoid rounding the 64-bit maxima up as doubles.
static void int_range(rumi_dtype d, double *lo, double *hiExcl) {
  switch (d) {
  case RUMI_DT_UINT8: *lo = 0; *hiExcl = 256.0; break;
  case RUMI_DT_UINT16: *lo = 0; *hiExcl = 65536.0; break;
  case RUMI_DT_UINT32: *lo = 0; *hiExcl = 4294967296.0; break;
  case RUMI_DT_UINT64: *lo = 0; *hiExcl = 18446744073709551616.0; break;
  case RUMI_DT_INT8: *lo = -128.0; *hiExcl = 128.0; break;
  case RUMI_DT_INT16: *lo = -32768.0; *hiExcl = 32768.0; break;
  case RUMI_DT_INT32: *lo = -2147483648.0; *hiExcl = 2147483648.0; break;
  default: *lo = -9223372036854775808.0; *hiExcl = 9223372036854775808.0; break;
  }
}

static int int_fits(rumi_dtype d, double v) {
  double lo, hi;
  int_range(d, &lo, &hi);
  return R_FINITE(v) && v == floor(v) && v >= lo && v < hi;
}

// The limit is after rounding, as -3.4028235e+38 stands for the lowest float32.
static int f32_overflows(double v) { return R_FINITE(v) && isinf((float)v); }

// Round to IEEE half; report finite values beyond its range.
static uint16_t f64_to_f16(double v, int *overflow) {
  *overflow = 0;
  uint16_t sign = signbit(v) ? 0x8000u : 0;
  double a = fabs(v);
  if (ISNAN(v))
    return 0x7E00u;
  if (!R_FINITE(v))
    return sign | 0x7C00u;
  if (a < ldexp(1.0, -14)) // subnormal: units of 2^-24
    return sign | (uint16_t)nearbyint(ldexp(a, 24));
  int e;
  frexp(a, &e);
  e -= 1; // a = s * 2^e with s in [1, 2)
  double q = nearbyint(ldexp(a, 10 - e));
  if (q == 2048.0) {
    q = 1024.0;
    e += 1;
  }
  if (e > 15) {
    *overflow = 1;
    return sign | 0x7C00u;
  }
  return sign | (uint16_t)((e + 15) << 10) | (uint16_t)(q - 1024.0);
}

static void store(uint8_t *p, rumi_dtype d, double v) {
  switch (d) {
  case RUMI_DT_UINT8: case RUMI_DT_BOOL: *p = (uint8_t)v; break;
  case RUMI_DT_INT8: *(int8_t *)p = (int8_t)v; break;
  case RUMI_DT_UINT16: { uint16_t t = (uint16_t)v; memcpy(p, &t, 2); break; }
  case RUMI_DT_INT16: { int16_t t = (int16_t)v; memcpy(p, &t, 2); break; }
  case RUMI_DT_UINT32: { uint32_t t = (uint32_t)v; memcpy(p, &t, 4); break; }
  case RUMI_DT_INT32: { int32_t t = (int32_t)v; memcpy(p, &t, 4); break; }
  case RUMI_DT_UINT64: { uint64_t t = (uint64_t)v; memcpy(p, &t, 8); break; }
  case RUMI_DT_INT64: { int64_t t = (int64_t)v; memcpy(p, &t, 8); break; }
  case RUMI_DT_FLOAT16: { int o; uint16_t t = f64_to_f16(v, &o); memcpy(p, &t, 2); break; }
  case RUMI_DT_FLOAT32: { float t = (float)v; memcpy(p, &t, 4); break; }
  default: memcpy(p, &v, 8); break;
  }
}

// Fails unless v, sample i of x, can be stored as d. Floats round to nearest.
static void check_value(const rumi_dtype_info *info, double v, R_xlen_t i) {
  rumi_dtype d = (rumi_dtype)info->code;
  if (d == RUMI_DT_BOOL) {
    if (v != 0 && v != 1)
      bad("value %.17g at position %.0f is not TRUE or FALSE", v,
          (double)i + 1);
  } else if (is_int_type(d)) {
    if (!int_fits(d, v))
      bad("value %.17g at position %.0f does not fit %s", v, (double)i + 1,
          info->name);
  } else if (d == RUMI_DT_FLOAT32) {
    if (f32_overflows(v))
      bad("value %.17g at position %.0f is outside the float32 range", v,
          (double)i + 1);
  } else if (d == RUMI_DT_FLOAT16) {
    int overflow;
    f64_to_f16(v, &overflow);
    if (overflow)
      bad("value %.17g at position %.0f is outside the float16 range", v,
          (double)i + 1);
  }
}

// Preserve float64 NaN payloads when no sentinel is given.
SEXP rumi_r_geozl_pack(SEXP x, SEXP dtype_s, SEXP nodata_s) {
  const rumi_dtype_info *info = dtype_arg(dtype_s);
  rumi_dtype d = (rumi_dtype)info->code;
  size_t w = info->storage_bytes;
  if (TYPEOF(x) == RAWSXP) {
    if ((size_t)XLENGTH(x) % w != 0)
      bad("a raw vector of %s samples needs a length divisible by %d",
          info->name, (int)w);
    return x;
  }
  if (TYPEOF(x) != INTSXP && TYPEOF(x) != REALSXP && TYPEOF(x) != LGLSXP)
    bad("`x` must be a double, integer, logical or raw vector, not %s",
        Rf_type2char(TYPEOF(x)));
  if (!packs(d))
    bad("%s samples take `x` as a raw vector", info->name);
  int hasNodata = !Rf_isNull(nodata_s);
  double nodata = hasNodata ? Rf_asReal(nodata_s) : 0.0;
  R_xlen_t n = XLENGTH(x);
  SEXP out = PROTECT(Rf_allocVector(RAWSXP, n * (R_xlen_t)w));
  uint8_t *dst = RAW(out);
  const int *ix = TYPEOF(x) == REALSXP ? NULL
                  : TYPEOF(x) == INTSXP ? INTEGER(x) : LOGICAL(x);
  const double *dx = ix ? NULL : REAL(x);
  // bit64 holds an int64 in the bytes of each double, the smallest one as NA.
  int wide = dx != NULL && Rf_inherits(x, "integer64");
  for (R_xlen_t i = 0; i < n; ++i) {
    double v;
    int missing;
    if (ix) {
      missing = ix[i] == NA_INTEGER;
      v = missing ? NA_REAL : ix[i];
    } else if (wide) {
      int64_t t;
      memcpy(&t, &dx[i], 8);
      missing = t == INT64_MIN;
      v = missing ? NA_REAL : (double)t;
      // Past 2^53 the double lost digits.
      if (!missing && (d == RUMI_DT_INT64 || (d == RUMI_DT_UINT64 && t >= 0))) {
        memcpy(dst + (size_t)i * w, &t, 8);
        continue;
      }
    } else {
      v = dx[i];
      missing = ISNAN(v);
    }
    if (missing) {
      if (hasNodata)
        v = nodata;
      else if (d == RUMI_DT_BOOL)
        bad("`x` has NA at position %.0f, which bool cannot hold",
            (double)i + 1);
      else if (is_int_type(d))
        bad("`x` has NA at position %.0f, which %s cannot hold. Put "
            "Nodata(value) in the chain", (double)i + 1, info->name);
    }
    check_value(info, v, i);
    store(dst + (size_t)i * w, d, v);
  }
  UNPROTECT(1);
  return out;
}

// Convert integer64 values to doubles without rounding.
SEXP rumi_r_integer64(SEXP x, SEXP name) {
  R_xlen_t n = XLENGTH(x);
  SEXP out = PROTECT(Rf_allocVector(REALSXP, n));
  for (R_xlen_t i = 0; i < n; ++i) {
    int64_t t;
    memcpy(&t, REAL(x) + i, 8);
    double v = (double)t;
    if (v >= 9223372036854775808.0 || (int64_t)v != t)
      bad("`%s` has more digits than a double holds",
          CHAR(STRING_ELT(name, 0)));
    REAL(out)[i] = t == INT64_MIN ? NA_REAL : v;
  }
  UNPROTECT(1);
  return out;
}

// The bits of a nodata as a sample of a dtype. The core refuses a Nodata on the
// dtypes whose values GeoZL does not read.
static uint64_t nodata_bits(const rumi_dtype_info *info, double v) {
  rumi_dtype d = (rumi_dtype)info->code;
  if (!packs(d) || d == RUMI_DT_BOOL)
    return 0;
  if (ISNAN(v) && is_int_type(d))
    bad("a %s tile has no NaN, so nodata needs a value", info->name);
  if (!ISNAN(v) && d == RUMI_DT_FLOAT16)
    bad("a half float carries no sentinel, NaN still works on one");
  if (is_int_type(d) ? !int_fits(d, v)
                     : d == RUMI_DT_FLOAT32 && f32_overflows(v))
    bad("nodata %.17g does not fit %s", v, info->name);
  uint64_t bits = 0;
  store((uint8_t *)&bits, d, v);
  return bits;
}

enum { CODEC_FIELDS = 9, GROUP_FIELDS = 11, GROUPS = 8, GROUP_BANDS = 8 };

// A chain from the list that .fields() writes, nine numbers for each codec and
// eleven for each of its groups.
static const rumi_geozl_codec *chain_arg(SEXP s, const rumi_dtype_info *info,
                                         size_t *codecs) {
  *codecs = (size_t)XLENGTH(s);
  rumi_geozl_codec *chain =
      (rumi_geozl_codec *)R_alloc(*codecs, sizeof(rumi_geozl_codec));
  for (size_t i = 0; i < *codecs; ++i) {
    const SEXP fields = VECTOR_ELT(s, (R_xlen_t)i);
    const double *f = REAL(fields);
    chain[i] = (rumi_geozl_codec){
        .kind = (int)f[0],
        .axis = (int)f[1],
        .error = f[2],
        .a = f[3],
        .b = f[4],
        .nodata = f[0] == RUMI_GEOZL_NODATA ? nodata_bits(info, f[5]) : 0,
        .divisor = (uint64_t)f[6],
        .level = (int)f[7],
        .sort = (int)f[8],
        .numGroups = (size_t)(XLENGTH(fields) - CODEC_FIELDS) / GROUP_FIELDS,
    };
    f += CODEC_FIELDS;
    // The check of the chain refuses a longer list.
    for (size_t g = 0; g < chain[i].numGroups && g < GROUPS;
         ++g, f += GROUP_FIELDS) {
      rumi_geozl_group *group = &chain[i].groups[g];
      group->numPlanes = (unsigned char)f[0];
      for (int k = 0; k < GROUP_BANDS; ++k)
        group->planes[k] = (unsigned char)f[1 + k];
      group->predictedBy = (unsigned char)f[9];
      group->rmse = f[10];
    }
  }
  return chain;
}

// The groups of a satellite in the numbers that chain_arg reads, one in each
// column.
SEXP rumi_r_geozl_product(SEXP name, SEXP rmse) {
  rumi_geozl_codec codec;
  fail(rumi_geozl_product(CHAR(STRING_ELT(name, 0)), Rf_asReal(rmse), &codec));
  SEXP out = PROTECT(Rf_allocMatrix(REALSXP, GROUP_FIELDS, (int)codec.numGroups));
  double *f = REAL(out);
  for (size_t g = 0; g < codec.numGroups; ++g, f += GROUP_FIELDS) {
    const rumi_geozl_group *group = &codec.groups[g];
    f[0] = group->numPlanes;
    for (int k = 0; k < GROUP_BANDS; ++k)
      f[1 + k] = group->planes[k];
    f[9] = group->predictedBy;
    f[10] = group->rmse;
  }
  UNPROTECT(1);
  return out;
}

SEXP rumi_r_geozl_chain_check(SEXP chain_s) {
  // The check does not look at the nodata, and a float64 holds any.
  SEXP any = PROTECT(Rf_mkString("float64"));
  size_t codecs;
  const rumi_geozl_codec *chain = chain_arg(chain_s, dtype_arg(any), &codecs);
  UNPROTECT(1);
  fail(rumi_geozl_chain_check(chain, codecs));
  return R_NilValue;
}

typedef struct {
  unsigned char *frame;
  size_t size;
} frame_copy;

static SEXP frame_to_r(void *data) {
  frame_copy *c = data;
  SEXP out = Rf_allocVector(RAWSXP, (R_xlen_t)c->size);
  memcpy(RAW(out), c->frame, c->size);
  return out;
}

static void frame_free(void *data, Rboolean jump) {
  (void)jump;
  rumi_free(((frame_copy *)data)->frame);
}

SEXP rumi_r_geozl_compress(SEXP bytes, SEXP dims_s, SEXP dtype_s, SEXP chain_s) {
  const rumi_dtype_info *info = dtype_arg(dtype_s);
  size_t codecs, ndim = (size_t)XLENGTH(dims_s);
  const rumi_geozl_codec *chain = chain_arg(chain_s, info, &codecs);
  // C order is the reverse of R's.
  size_t *shape = (size_t *)R_alloc(ndim, sizeof *shape);
  double size = info->storage_bytes;
  for (size_t i = 0; i < ndim; ++i) {
    shape[i] = (size_t)REAL(dims_s)[ndim - 1 - i];
    size *= (double)shape[i];
  }
  // The core reads as many bytes as the shape says.
  if (size != (double)XLENGTH(bytes))
    bad("the dimensions of `x` do not match its samples");
  // OpenZL needs a non-null pointer even for an empty stream.
  static const uint64_t empty = 0;
  const void *tile = XLENGTH(bytes) ? (const void *)RAW(bytes) : &empty;
  frame_copy c = {NULL, 0};
  fail(rumi_geozl_compress(chain, codecs, (rumi_dtype)info->code, shape, ndim,
                           tile, &c.frame, &c.size));
  // Free the native frame if the R copy raises.
  return R_UnwindProtect(frame_to_r, &c, frame_free, &c, NULL);
}
