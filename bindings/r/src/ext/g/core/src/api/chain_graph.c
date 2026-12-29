#include "chain_graph.h"

#include "codecs/wavelet/groups.h"
#include "codecs/wavelet/layout.h" // WAVELET_MAX_EXTENT
#include "common/fail.h"
#include "common/half.h"
#include "geozl/dtype.h"
#include "geozl/geozl.h"

#include "openzl/codecs/zl_constant.h"
#include "openzl/codecs/zl_conversion.h"
#include "openzl/codecs/zl_divide_by.h"
#include "openzl/codecs/zl_entropy.h"
#include "openzl/codecs/zl_field_lz.h"
#include "openzl/codecs/zl_generic.h"
#include "openzl/codecs/zl_illegal.h"
#include "openzl/codecs/zl_sparse_num.h"
#include "openzl/codecs/zl_store.h"
#include "openzl/codecs/zl_tokenize.h"
#include "openzl/codecs/zl_zstd.h"
#include "openzl/zl_graph_api.h"
#include "openzl/zl_input.h"

#include <math.h>
#include <string.h>

// Above this share of one value, Categorical takes field LZ. It was measured on
// synthetic class maps.
#define CATEGORICAL_LZ 0.95

// Above this share of one value, Sparse stores the runs of it.
#define SPARSE_DOMINANT 0.5

// Count the dominant value with Boyer-Moore followed by an exact pass.
static size_t dominant_count(const void *src, size_t n, size_t eltWidth) {
  const unsigned char *p = (const unsigned char *)src;
  uint64_t cand = 0;
  size_t votes = 0;
  for (size_t i = 0; i < n; ++i) {
    uint64_t v = 0;
    memcpy(&v, p + i * eltWidth, eltWidth);
    if (votes == 0) {
      cand = v;
      votes = 1;
    } else if (v == cand) {
      ++votes;
    } else {
      --votes;
    }
  }
  size_t hits = 0;
  for (size_t i = 0; i < n; ++i) {
    uint64_t v = 0;
    memcpy(&v, p + i * eltWidth, eltWidth);
    hits += (v == cand);
  }
  return hits;
}

// The same count for byte streams. Four histograms so consecutive equal bytes
// do not wait on each other's increment.
static size_t dominant_count_u8(const unsigned char *p, size_t n) {
  size_t h[4][256] = {{0}};
  size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    h[0][p[i]]++;
    h[1][p[i + 1]]++;
    h[2][p[i + 2]]++;
    h[3][p[i + 3]]++;
  }
  for (; i < n; ++i)
    h[0][p[i]]++;
  size_t hits = 0;
  for (int s = 0; s < 256; ++s) {
    const size_t c = h[0][s] + h[1][s] + h[2][s] + h[3][s];
    hits = c > hits ? c : hits;
  }
  return hits;
}

// Select constant, field LZ or entropy by the dominant symbol's share.
static ZL_Report categorical_fg(ZL_Graph *g, ZL_Edge *inputs[],
                                size_t nbInputs) {
  (void)g;
  (void)nbInputs;
  const ZL_Input *in = ZL_Edge_getData(inputs[0]);
  const size_t n = ZL_Input_numElts(in);
  // ZL_GRAPH_CONSTANT refuses an empty stream, and an empty one has no dominant
  // symbol to measure.
  if (n == 0)
    return ZL_Edge_setDestination(inputs[0], ZL_GRAPH_ENTROPY);

  const size_t hits =
      dominant_count(ZL_Input_ptr(in), n, ZL_Input_eltWidth(in));
  ZL_GraphID dst = ZL_GRAPH_ENTROPY;
  if (hits == n)
    dst = ZL_GRAPH_CONSTANT;
  else if ((double)hits > CATEGORICAL_LZ * (double)n)
    dst = ZL_GRAPH_FIELD_LZ;
  return ZL_Edge_setDestination(inputs[0], dst);
}

// Select sparse_num for dominated streams.
static ZL_Report sparse_fg(ZL_Graph *g, ZL_Edge *inputs[], size_t nbInputs) {
  (void)nbInputs;
  const ZL_Input *in = ZL_Edge_getData(inputs[0]);
  const size_t n = ZL_Input_numElts(in);
  const size_t w = ZL_Input_eltWidth(in);
  const size_t hits = w == 1 ? dominant_count_u8(ZL_Input_ptr(in), n)
                             : dominant_count(ZL_Input_ptr(in), n, w);
  ZL_GraphID dst = w <= 2 ? ZL_GRAPH_ENTROPY : ZL_GRAPH_NUMERIC;
  if ((double)hits > SPARSE_DOMINANT * (double)n)
    dst = ZL_Graph_getCustomGraphs(g).graphids[0];
  return ZL_Edge_setDestination(inputs[0], dst);
}

static ZL_GraphID function_graph(ZL_Compressor *c, const char *name,
                                 ZL_FunctionGraphFn fn,
                                 const ZL_GraphID used[3]) {
  static const ZL_Type numeric = ZL_Type_numeric;
  const ZL_FunctionGraphDesc desc = {
      .name = name,
      .graph_f = fn,
      .inputTypeMasks = &numeric,
      .nbInputs = 1,
      .customGraphs = used,
      .nbCustomGraphs = 3,
  };
  return ZL_Compressor_registerFunctionGraph(c, &desc);
}

// A node and the graphs that take its outputs. Any of them can be illegal.
static ZL_GraphID node_graph2(ZL_Compressor *c, ZL_NodeID node,
                              ZL_GraphID first, ZL_GraphID second) {
  if (!ZL_NodeID_isValid(node) || !ZL_GraphID_isValid(first) ||
      !ZL_GraphID_isValid(second))
    return ZL_GRAPH_ILLEGAL;
  return ZL_Compressor_registerStaticGraph_fromNode(
      c, node, ZL_GRAPHLIST(first, second));
}

static ZL_GraphID node_graph(ZL_Compressor *c, ZL_NodeID node,
                             ZL_GraphID next) {
  if (!ZL_NodeID_isValid(node) || !ZL_GraphID_isValid(next))
    return ZL_GRAPH_ILLEGAL;
  return ZL_Compressor_registerStaticGraph_fromNode1o(c, node, next);
}

typedef struct {
  ZL_Compressor *c;
  const geozl_codec *chain;
  size_t length;
  const geozl_tile *tile;
  geozl_codec quant;         // the quantizer of the chain with its a and b
  geozl_quant_params params; // and its grid
  int nanHoles;              // the quantizer meets a NaN that no Nodata marks
  uint16_t waveletNodata;    // the sample that Wavelet takes for no data
  char *err;
  size_t errSize;
} builder;

// What a codec receives.
typedef struct {
  size_t width; // bytes of a sample
  int narrowed; // or fewer, which depends on the values of the tile
  int bytes;    // plain bytes, which OpenZL tells apart from 1-byte numbers
  int shorter;  // fewer samples than the tile has
} stream;

static ZL_NodeID predictor_node(ZL_Compressor *c, int kind,
                                const geozl_axis *at) {
  switch (kind) {
  case GEOZL_CODEC_DELTA:
    return at->width == 1 ? geozl_node_delta_w(c, at->length)
                          : geozl_node_delta_n(c, at->width, at->planes);
  case GEOZL_CODEC_PLANAR:
    return geozl_node_planar(c, at->width, at->planes);
  case GEOZL_CODEC_MED:
    return geozl_node_med(c, at->width, at->planes);
  case GEOZL_CODEC_AVERAGE:
    return geozl_node_average(c, at->width, at->planes);
  default:
    return geozl_node_wp_static(c, at->width, at->planes);
  }
}

// The value of a sample from its low bits, without casts from unsigned to
// signed that C leaves to the compiler.
static double sample_value(int dtype, uint64_t bits) {
  const uint64_t sign = (uint64_t)1 << (8 * geozl_dtype_width(dtype) - 1);
  bits &= sign | (sign - 1);
  switch (dtype) {
  case GEOZL_DT_I8:
  case GEOZL_DT_I16:
  case GEOZL_DT_I32:
  case GEOZL_DT_I64:
    // Negate as an integer, or a small negative int64 rounds to 0.
    return (bits & sign) ? -(double)(sign - (bits & (sign - 1))) : (double)bits;
  case GEOZL_DT_F16:
    return (double)geozl_half_to_float((uint16_t)bits);
  case GEOZL_DT_F32: {
    const uint32_t u = (uint32_t)bits;
    float f;
    memcpy(&f, &u, sizeof f);
    return (double)f;
  }
  case GEOZL_DT_F64: {
    double d;
    memcpy(&d, &bits, sizeof d);
    return d;
  }
  default:
    return (double)bits;
  }
}

static size_t row_length(const geozl_tile *tile) {
  return tile->ndim == 0 ? tile->numElts : tile->shape[tile->ndim - 1];
}

// Put a mask before rest, which takes the tile without its holes.
static ZL_GraphID mask_graph(const builder *b, geozl_nodata_mode mode,
                             uint64_t bits, double reach, ZL_GraphID rest) {
  const size_t row = row_length(b->tile);
  const ZL_NodeID node =
      geozl_node_nodata(b->c, row <= UINT32_MAX ? (uint32_t)row : 0, mode, bits,
                        b->tile->dtype, reach);
  return node_graph2(b->c, node, rest, ZL_GRAPH_COMPRESS_GENERIC);
}

static ZL_GraphID nodata_graph(const builder *b, ZL_GraphID rest) {
  // The decoder refuses an empty mask.
  if (b->tile->numElts == 0)
    return rest;
  const uint64_t bits = b->chain[0].nodata;
  const int next = b->chain[1].kind;
  if (next == GEOZL_CODEC_WAVELET)
    return (uint16_t)bits == b->waveletNodata
               ? rest
               : mask_graph(b, GEOZL_NODATA_VALUE_LOWEST, bits, INFINITY, rest);
  const double hole = sample_value(b->tile->dtype, bits);
  const double reach =
      geozl_codec_is_quant(next) ? geozl_quant_reach(&b->quant, hole) : 0.0;
  return mask_graph(b, isnan(hole) ? GEOZL_NODATA_NAN : GEOZL_NODATA_VALUE,
                    bits, reach, rest);
}

static ZL_GraphID quant_graph(const builder *b, ZL_GraphID rest) {
  const ZL_GraphID graph = node_graph(
      b->c, geozl_quant_node(b->c, &b->params, b->tile->dtype), rest);
  return b->nanHoles ? mask_graph(b, GEOZL_NODATA_NAN, 0, INFINITY, graph)
                     : graph;
}

// A codec of OpenZL that goes in the middle of a chain. OpenZL compresses the
// output that the chain does not go on with.
typedef struct {
  ZL_StandardNodeID id;
  size_t width; // bytes of the samples that it takes, 0 for any
  int outputs;  // the chain goes on with the last one
  enum {
    SAMPLES,
    SHORTER,  // samples without the first one, which goes in the codec header
    NARROWER, // samples of as few bytes as their values need
    BYTES,    // plain bytes
  } leaves;
} openzl_middle;

static const openzl_middle kMiddles[] = {
    [GEOZL_OPENZL_ZIGZAG] = {ZL_StandardNodeID_zigzag, 0, 1, SAMPLES},
    [GEOZL_OPENZL_DELTA_INT] = {ZL_StandardNodeID_delta_int, 0, 1, SHORTER},
    [GEOZL_OPENZL_DIVIDE_BY] = {ZL_StandardNodeID_divide_by, 0, 1, SAMPLES},
    [GEOZL_OPENZL_RANGE_PACK] = {ZL_StandardNodeID_range_pack, 0, 1, NARROWER},
    [GEOZL_OPENZL_TRANSPOSE_SPLIT] = {ZL_StandardNodeID_transpose_split, 0, 1,
                                      BYTES},
    // The table of values, and the position of each sample in it.
    [GEOZL_OPENZL_TOKENIZE_NUMERIC] = {ZL_StandardNodeID_tokenize_numeric, 0, 2,
                                       NARROWER},
    // The sign with the fraction, and the exponent.
    [GEOZL_OPENZL_FLOAT16_DECONSTRUCT] = {ZL_StandardNodeID_float16_deconstruct,
                                          2, 2, BYTES},
    [GEOZL_OPENZL_BFLOAT16_DECONSTRUCT] =
        {ZL_StandardNodeID_bfloat16_deconstruct, 2, 2, BYTES},
    [GEOZL_OPENZL_FLOAT32_DECONSTRUCT] = {ZL_StandardNodeID_float32_deconstruct,
                                          4, 2, BYTES},
};

static const ZL_StandardGraphID kEndings[] = {
    [GEOZL_OPENZL_ENTROPY] = ZL_StandardGraphID_entropy,
    [GEOZL_OPENZL_HUFFMAN] = ZL_StandardGraphID_huffman,
    [GEOZL_OPENZL_FSE] = ZL_StandardGraphID_fse,
    [GEOZL_OPENZL_ZSTD] = ZL_StandardGraphID_zstd,
    [GEOZL_OPENZL_FIELD_LZ] = ZL_StandardGraphID_field_lz,
    [GEOZL_OPENZL_BITPACK] = ZL_StandardGraphID_bitpack,
    [GEOZL_OPENZL_FLATPACK] = ZL_StandardGraphID_flatpack,
    [GEOZL_OPENZL_CONSTANT] = ZL_StandardGraphID_constant,
    [GEOZL_OPENZL_COMPRESS] = ZL_StandardGraphID_compress_generic,
    [GEOZL_OPENZL_STORE] = ZL_StandardGraphID_store,
};

static int takes_bytes(int kind) {
  return kind == GEOZL_OPENZL_TRANSPOSE_SPLIT ||
         (kind >= GEOZL_OPENZL_ENTROPY && kind != GEOZL_OPENZL_FIELD_LZ);
}

// Entropy coding reads samples of 1 or 2 bytes.
static int too_wide(const builder *b, int kind, stream in) {
  return in.width > 2 && !in.narrowed &&
         geozl_fail(b->err, b->errSize,
                    "%s takes samples of 1 or 2 bytes, and these have %zu. Put "
                    "TransposeSplit before it",
                    geozl_codec_name(kind), in.width);
}

static ZL_NodeID openzl_node(ZL_Compressor *c, const geozl_codec *codec,
                             ZL_StandardNodeID id) {
  if (codec->kind == GEOZL_OPENZL_DIVIDE_BY && codec->divisor != 0)
    return ZL_Compressor_registerDivideByNode(c, codec->divisor);
  if (codec->kind == GEOZL_OPENZL_TOKENIZE_NUMERIC && codec->sort) {
    const ZL_RESULT_OF(ZL_NodeID) sorted =
        ZL_Compressor_parameterizeTokenizeNode(c, ZL_Type_numeric, true);
    return ZL_RES_isError(sorted) ? ZL_NODE_ILLEGAL : ZL_RES_value(sorted);
  }
  return ZL_MAKE_NODE_ID(id);
}

// The last two axes of a tile are its rows and columns, and the others count
// its bands.
static int bands_refused(const builder *b, size_t bands) {
  const geozl_tile *tile = b->tile;
  if (tile->dtype != GEOZL_DT_U16 && tile->dtype != GEOZL_DT_I16)
    return geozl_fail(b->err, b->errSize,
                      "Wavelet takes uint16 or int16 samples");
  if (tile->ndim < 2)
    return geozl_fail(b->err, b->errSize,
                      "Wavelet takes a tile with rows and columns. Reshape it");
  size_t planes = 1;
  for (size_t i = 0; i + 2 < tile->ndim; ++i)
    planes *= tile->shape[i];
  if (planes != bands)
    return geozl_fail(b->err, b->errSize,
                      "Wavelet takes a tile with the %zu bands of its groups, "
                      "and this one has %zu",
                      bands, planes);
  for (size_t i = tile->ndim - 2; i < tile->ndim; ++i)
    if (tile->shape[i] == 0 || tile->shape[i] > WAVELET_MAX_EXTENT)
      return geozl_fail(b->err, b->errSize,
                        "Wavelet takes 1 to %d rows and columns, not %zu",
                        WAVELET_MAX_EXTENT, tile->shape[i]);
  return 0;
}

// In uint16 it is 0. In int16 it is the sample of Nodata when no other one is
// under it, and otherwise the lowest value, which leaves Nodata to a mask.
static uint16_t wavelet_nodata(const geozl_codec *first,
                               const geozl_tile *tile) {
  const uint16_t *x = tile->src;
  if (tile->dtype != GEOZL_DT_I16)
    return 0;
  // With the sign turned, the order is that of unsigned numbers.
  uint16_t nodata =
      first->kind == GEOZL_CODEC_NODATA ? (uint16_t)first->nodata ^ 0x8000 : 0;
  for (size_t i = 0; i < tile->numElts; ++i)
    nodata = (x[i] ^ 0x8000) < nodata ? 0 : nodata;
  return nodata ^ 0x8000;
}

static ZL_GraphID wavelet_graph(const builder *b, const geozl_codec *codec) {
  const size_t bands = wavelet_groups_planes(codec->groups, codec->numGroups);
  if (bands_refused(b, bands))
    return ZL_GRAPH_ILLEGAL;
  const ZL_NodeID node = geozl_node_wavelet(
      b->c, (uint32_t)row_length(b->tile), (uint32_t)bands, codec->groups,
      codec->numGroups, b->tile->dtype, b->waveletNodata);
  return node_graph(b->c, node, ZL_GRAPH_STORE);
}

static ZL_GraphID build(const builder *b, size_t i, stream in);

static ZL_GraphID middle_graph(const builder *b, size_t i, stream in) {
  const geozl_codec *codec = &b->chain[i];
  const openzl_middle *middle = &kMiddles[codec->kind];
  if (middle->width != 0 && (middle->width != in.width || in.narrowed)) {
    geozl_fail(b->err, b->errSize,
               "%s takes samples of %zu bytes, and these have %s%zu",
               geozl_codec_name(codec->kind), middle->width,
               in.narrowed ? "up to " : "", in.width);
    return ZL_GRAPH_ILLEGAL;
  }
  // One byte has nothing to split.
  if (codec->kind == GEOZL_OPENZL_TRANSPOSE_SPLIT && in.width == 1)
    return build(b, i + 1, in);

  stream out = in;
  out.shorter |= middle->leaves == SHORTER;
  out.narrowed |= middle->leaves == NARROWER;
  if (middle->leaves == BYTES)
    out = (stream){.width = 1, .bytes = 1, .shorter = in.shorter};
  const ZL_GraphID next = build(b, i + 1, out);
  const ZL_NodeID node = openzl_node(b->c, codec, middle->id);
  return middle->outputs == 1
             ? node_graph(b->c, node, next)
             : node_graph2(b->c, node, ZL_GRAPH_COMPRESS_GENERIC, next);
}

static ZL_GraphID ending_graph(const builder *b, const geozl_codec *codec,
                               stream in) {
  switch (codec->kind) {
  case GEOZL_OPENZL_ENTROPY:
  case GEOZL_OPENZL_HUFFMAN:
    if (too_wide(b, codec->kind, in))
      return ZL_GRAPH_ILLEGAL;
    break;
  case GEOZL_OPENZL_ZSTD:
    if (codec->level != 0)
      return ZL_Compressor_registerZstdGraph_withLevel(b->c, codec->level);
    break;
  case GEOZL_OPENZL_FIELD_LZ:
    if (codec->level != 0)
      return ZL_Compressor_registerFieldLZGraph_withLevel(b->c, codec->level);
    break;
  default:
    break;
  }
  return ZL_MAKE_GRAPH_ID(kEndings[codec->kind]);
}

// The graph of the chain from codec i on.
static ZL_GraphID build(const builder *b, size_t i, stream in) {
  ZL_Compressor *c = b->c;
  const geozl_codec *codec = &b->chain[i];
  if (in.bytes && !takes_bytes(codec->kind)) {
    in.bytes = 0;
    return node_graph(c, ZL_NODE_CONVERT_SERIAL_TO_NUM8, build(b, i, in));
  }
  if (codec->kind >= GEOZL_OPENZL_ENTROPY)
    return ending_graph(b, codec, in);
  if (codec->kind >= GEOZL_OPENZL_ZIGZAG)
    return middle_graph(b, i, in);

  switch (codec->kind) {
  case GEOZL_CODEC_NODATA:
    return nodata_graph(b, build(b, i + 1, in));

  case GEOZL_CODEC_QUANT_LINEAR:
  case GEOZL_CODEC_QUANT_LOG:
  case GEOZL_CODEC_QUANT_SQRT:
    return quant_graph(b, build(b, i + 1, in));

  case GEOZL_CODEC_DELTA:
  case GEOZL_CODEC_PLANAR:
  case GEOZL_CODEC_MED:
  case GEOZL_CODEC_AVERAGE:
  case GEOZL_CODEC_WP_STATIC: {
    geozl_axis at;
    if (geozl_axis_refused(codec, b->tile, &at, b->err, b->errSize))
      return ZL_GRAPH_ILLEGAL;
    if (in.shorter && row_length(b->tile) != b->tile->numElts) {
      geozl_fail(b->err, b->errSize,
                 "%s needs every sample of the tile, and DeltaInt leaves out "
                 "the first one. Use Delta in place of DeltaInt",
                 geozl_codec_name(codec->kind));
      return ZL_GRAPH_ILLEGAL;
    }
    // Planar, Zigzag and a final Pfor or Lanes form one codec.
    if (codec->kind == GEOZL_CODEC_PLANAR && i + 3 == b->length &&
        codec[1].kind == GEOZL_OPENZL_ZIGZAG) {
      if (codec[2].kind == GEOZL_CODEC_PFOR)
        return node_graph(c,
                          geozl_node_planar_zigzag_pfor(c, at.width, at.planes),
                          ZL_GRAPH_STORE);
      if (codec[2].kind == GEOZL_CODEC_LANES)
        return node_graph2(
            c, geozl_node_planar_zigzag_lanes(c, at.width, at.planes),
            ZL_GRAPH_ENTROPY, ZL_GRAPH_STORE);
    }
    return node_graph(c, predictor_node(c, codec->kind, &at),
                      build(b, i + 1, in));
  }

  case GEOZL_CODEC_CATEGORICAL: {
    if (too_wide(b, codec->kind, in))
      return ZL_GRAPH_ILLEGAL;
    const ZL_GraphID used[3] = {ZL_GRAPH_CONSTANT, ZL_GRAPH_FIELD_LZ,
                                ZL_GRAPH_ENTROPY};
    return function_graph(c, "geozl_categorical", categorical_fg, used);
  }

  case GEOZL_CODEC_SPARSE: {
    // Run lengths and literals use OpenZL's numeric graph.
    const ZL_GraphID used[3] = {node_graph2(c, ZL_NODE_SPARSE_NUM_AUTO,
                                            ZL_GRAPH_NUMERIC, ZL_GRAPH_NUMERIC),
                                ZL_GRAPH_ENTROPY, ZL_GRAPH_NUMERIC};
    if (!ZL_GraphID_isValid(used[0]))
      return ZL_GRAPH_ILLEGAL;
    return function_graph(c, "geozl_sparse", sparse_fg, used);
  }

  case GEOZL_CODEC_PFOR:
    return node_graph(c, geozl_node_pfor(c), ZL_GRAPH_STORE);

  case GEOZL_CODEC_LANES:
    return node_graph2(c, geozl_node_lanes(c), ZL_GRAPH_ENTROPY,
                       ZL_GRAPH_STORE);

  default: // GEOZL_CODEC_WAVELET
    return wavelet_graph(b, codec);
  }
}

ZL_GraphID geozl_chain_graph(ZL_Compressor *c, const geozl_codec *chain,
                             size_t length, const geozl_tile *tile, char *err,
                             size_t errSize) {
  builder b = {.c = c,
               .chain = chain,
               .length = length,
               .tile = tile,
               .err = err,
               .errSize = errSize};
  const int marked = chain[0].kind == GEOZL_CODEC_NODATA;
  if (geozl_codec_is_quant(chain[marked].kind)) {
    const int nanMarked =
        marked && isnan(sample_value(tile->dtype, chain[0].nodata));
    const geozl_samples in = {.src = tile->src,
                              .numElts = tile->numElts,
                              .dtype = tile->dtype,
                              .skipValue = marked && !nanMarked,
                              .value = chain[0].nodata};
    geozl_range range;
    b.quant = chain[marked];
    if (geozl_quant_scan(&in, &range, err, errSize) != 0 ||
        geozl_quant_fit(&b.quant, &in, &range, row_length(tile), err,
                        errSize) != 0 ||
        geozl_quant_resolve(&b.quant, tile->dtype, &range, &b.params, err,
                            errSize) != 0)
      return ZL_GRAPH_ILLEGAL;
    b.nanHoles = range.anyNan && !nanMarked;
  }
  if (chain[length - 1].kind == GEOZL_CODEC_WAVELET)
    b.waveletNodata = wavelet_nodata(&chain[0], tile);
  const stream samples = {.width = geozl_dtype_width(tile->dtype)};
  return build(&b, 0, samples);
}
