#include "chain.h"
#include "quant.h"

#include "codecs/wavelet/groups.h"
#include "common/fail.h"
#include "geozl/dtype.h"

static const char *const kNames[] = {
    [GEOZL_CODEC_NODATA] = "Nodata",
    [GEOZL_CODEC_QUANT_LINEAR] = "QuantLinear",
    [GEOZL_CODEC_QUANT_LOG] = "QuantLog",
    [GEOZL_CODEC_QUANT_SQRT] = "QuantSqrt",
    [GEOZL_CODEC_DELTA] = "Delta",
    [GEOZL_CODEC_PLANAR] = "Planar",
    [GEOZL_CODEC_MED] = "Med",
    [GEOZL_CODEC_AVERAGE] = "Average",
    [GEOZL_CODEC_WP_STATIC] = "WpStatic",
    [GEOZL_CODEC_CATEGORICAL] = "Categorical",
    [GEOZL_CODEC_SPARSE] = "Sparse",
    [GEOZL_CODEC_PFOR] = "Pfor",
    [GEOZL_CODEC_LANES] = "Lanes",
    [GEOZL_CODEC_WAVELET] = "Wavelet",

    [GEOZL_OPENZL_ZIGZAG] = "Zigzag",
    [GEOZL_OPENZL_DELTA_INT] = "DeltaInt",
    [GEOZL_OPENZL_DIVIDE_BY] = "DivideBy",
    [GEOZL_OPENZL_RANGE_PACK] = "RangePack",
    [GEOZL_OPENZL_TRANSPOSE_SPLIT] = "TransposeSplit",
    [GEOZL_OPENZL_TOKENIZE_NUMERIC] = "TokenizeNumeric",
    [GEOZL_OPENZL_FLOAT16_DECONSTRUCT] = "Float16Deconstruct",
    [GEOZL_OPENZL_BFLOAT16_DECONSTRUCT] = "BFloat16Deconstruct",
    [GEOZL_OPENZL_FLOAT32_DECONSTRUCT] = "Float32Deconstruct",
    [GEOZL_OPENZL_ENTROPY] = "Entropy",
    [GEOZL_OPENZL_HUFFMAN] = "Huffman",
    [GEOZL_OPENZL_FSE] = "Fse",
    [GEOZL_OPENZL_ZSTD] = "Zstd",
    [GEOZL_OPENZL_FIELD_LZ] = "FieldLz",
    [GEOZL_OPENZL_BITPACK] = "Bitpack",
    [GEOZL_OPENZL_FLATPACK] = "Flatpack",
    [GEOZL_OPENZL_CONSTANT] = "Constant",
    [GEOZL_OPENZL_COMPRESS] = "Compress",
    [GEOZL_OPENZL_STORE] = "Store",
};

const char *geozl_codec_name(int kind) {
  const int count = (int)(sizeof(kNames) / sizeof(kNames[0]));
  return kind >= 0 && kind < count ? kNames[kind] : NULL;
}

int geozl_chain_is_lossy(const geozl_codec *chain, size_t length) {
  for (size_t i = 0; i < length; ++i)
    if (geozl_codec_is_quant(chain[i].kind) ||
        chain[i].kind == GEOZL_CODEC_WAVELET)
      return 1;
  return 0;
}

int geozl_2d_chain_check_c(const geozl_codec *chain, size_t length,
                           char *errCtx, size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (chain == NULL || length == 0)
    return geozl_fail(errCtx, errCtxSize, "the chain has no codecs");
  if (length > GEOZL_CHAIN_MAX)
    return geozl_fail(errCtx, errCtxSize, "a chain has at most %d codecs",
                      GEOZL_CHAIN_MAX);

  for (size_t i = 0; i < length; ++i) {
    const int kind = chain[i].kind;
    const char *name = geozl_codec_name(kind);
    if (name == NULL)
      return geozl_fail(errCtx, errCtxSize, "there is no codec %d", kind);

    // These read the samples as they are in the tile, a value or an error in
    // their units. Every other codec leaves something else behind.
    if (kind == GEOZL_CODEC_NODATA && i != 0)
      return geozl_fail(
          errCtx, errCtxSize,
          "Nodata looks for a value of the tile, so it goes first");
    if ((geozl_codec_is_quant(kind) || kind == GEOZL_CODEC_WAVELET) && i != 0 &&
        !(i == 1 && chain[0].kind == GEOZL_CODEC_NODATA))
      return geozl_fail(errCtx, errCtxSize,
                        "the error of %s is in units of the tile, so it goes "
                        "first or right after Nodata",
                        name);

    if (geozl_codec_is_ending(kind) && i + 1 != length)
      return geozl_fail(errCtx, errCtxSize,
                        "%s ends a chain, and nothing goes after it", name);
    if (!geozl_codec_is_ending(kind) && i + 1 == length)
      return geozl_fail(errCtx, errCtxSize,
                        "a chain cannot end with %s. It needs a codec that "
                        "stores the samples, such as Pfor of GeoZL or Entropy "
                        "of OpenZL",
                        name);

    if (geozl_codec_is_quant(kind) &&
        geozl_quant_refused(&chain[i], errCtx, errCtxSize))
      return 1;
    if (kind == GEOZL_CODEC_WAVELET &&
        wavelet_groups_refused(
            chain[i].groups, chain[i].numGroups,
            wavelet_groups_planes(chain[i].groups, chain[i].numGroups), errCtx,
            errCtxSize))
      return 1;
  }
  return 0;
}

int geozl_axis_refused(const geozl_codec *predictor, const geozl_tile *tile,
                       geozl_axis *out, char *err, size_t errSize) {
  const char *name = geozl_codec_name(predictor->kind);
  const ptrdiff_t ndim = (ptrdiff_t)tile->ndim;
  const ptrdiff_t axis =
      predictor->axis < 0 ? predictor->axis + ndim : predictor->axis;
  if (axis < 0 || axis >= ndim)
    return geozl_fail(err, errSize,
                      "%s works along an axis that a tile of %zu %s does not "
                      "have. Reshape the tile or change the axis",
                      name, tile->ndim, tile->ndim == 1 ? "axis" : "axes");

  size_t planes = 1;
  size_t width = 1;
  if (tile->numElts != 0) {
    for (ptrdiff_t i = 0; i < axis; ++i)
      planes *= tile->shape[i];
    for (ptrdiff_t i = axis + 1; i < ndim; ++i)
      width *= tile->shape[i];
  }
  const size_t length = tile->shape[axis];
  if (length > UINT32_MAX || width > UINT32_MAX || planes > UINT32_MAX)
    return geozl_fail(err, errSize,
                      "%s counts at most %u samples at each side of its axis",
                      name, (unsigned)UINT32_MAX);
  out->length = (uint32_t)length;
  out->width = (uint32_t)width;
  out->planes = (uint32_t)planes;
  return 0;
}

int geozl_2d_chain_on_gpu_c(const geozl_codec *chain, size_t length,
                            int dtype) {
  if (geozl_2d_chain_check_c(chain, length, NULL, 0) != 0)
    return 0;
  const int last = chain[length - 1].kind;
  if (last == GEOZL_CODEC_WAVELET) // a Nodata of 0 leaves no mask
    return dtype == GEOZL_DT_U16 &&
           (length == 1 || (uint16_t)chain[0].nodata == 0);
  // Only a lone ending or its joined Planar and Zigzag form can run on the GPU.
  if (length != 1 && !(length == 3 && chain[0].kind == GEOZL_CODEC_PLANAR &&
                       chain[1].kind == GEOZL_OPENZL_ZIGZAG))
    return 0;
  const size_t width = geozl_dtype_width(dtype); // 0 for an unknown dtype
  return width != 0 && ((last == GEOZL_CODEC_PFOR && width <= 2) ||
                        (last == GEOZL_CODEC_LANES && width <= 4));
}

// Write the predictor number index to out, and return how many there are.
static size_t predictor_at(size_t index, int full, const size_t *shape,
                           size_t ndim, geozl_codec *out) {
  const int defaultKind = ndim < 2 ? GEOZL_CODEC_DELTA : GEOZL_CODEC_PLANAR;
  size_t count = 0;
  for (int kind = GEOZL_CODEC_DELTA; kind <= GEOZL_CODEC_WP_STATIC; ++kind) {
    if (!full && kind != defaultKind)
      continue;
    for (size_t back = 1; back <= ndim; ++back) {
      // A row has one neighbour, and Delta takes it.
      if (back == 1 && kind != GEOZL_CODEC_DELTA)
        continue;
      if (back > 2 && shape[ndim - back] < 2)
        continue;
      if (count++ == index) {
        out->kind = kind;
        out->axis = back <= 2 ? -(int)back : (int)(ndim - back);
      }
    }
  }
  return count;
}

// The ends of a candidate, and the widths of the samples that they read.
static const struct {
  int transpose;
  int kind;
  size_t minWidth;
  size_t maxWidth;
} kEnds[] = {
    {0, GEOZL_OPENZL_ENTROPY, 1, 2}, {0, GEOZL_OPENZL_FIELD_LZ, 1, 8},
    {0, GEOZL_OPENZL_ZSTD, 1, 8},    {0, GEOZL_CODEC_CATEGORICAL, 1, 2},
    {1, GEOZL_OPENZL_ENTROPY, 2, 8}, {1, GEOZL_OPENZL_ZSTD, 2, 8},
    {0, GEOZL_CODEC_PFOR, 1, 8},     {0, GEOZL_CODEC_LANES, 1, 8},
    {0, GEOZL_CODEC_SPARSE, 1, 8},
};

size_t geozl_2d_candidate_c(size_t index, int full, int dtype,
                            const size_t *shape, size_t ndim,
                            geozl_codec *chain, size_t capacity) {
  const size_t width = geozl_dtype_width(dtype);
  if (width == 0 || (shape == NULL && ndim != 0))
    return 0;
  size_t ends[sizeof(kEnds) / sizeof(kEnds[0])];
  size_t endCount = 0;
  for (size_t e = 0; e < sizeof(kEnds) / sizeof(kEnds[0]); ++e)
    if (width >= kEnds[e].minWidth && width <= kEnds[e].maxWidth)
      ends[endCount++] = e;

  // The last round has no predictor.
  geozl_codec out[4] = {{0}};
  const size_t round = index / endCount;
  const size_t predictors = predictor_at(round, full, shape, ndim, &out[0]);
  if (round > predictors)
    return 0;
  size_t length = 0;
  if (round < predictors) {
    out[1].kind = GEOZL_OPENZL_ZIGZAG;
    length = 2;
  }
  const size_t end = ends[index % endCount];
  if (kEnds[end].transpose)
    out[length++].kind = GEOZL_OPENZL_TRANSPOSE_SPLIT;
  out[length++].kind = kEnds[end].kind;

  for (size_t i = 0; i < length && i < capacity; ++i)
    chain[i] = out[i];
  return length;
}
