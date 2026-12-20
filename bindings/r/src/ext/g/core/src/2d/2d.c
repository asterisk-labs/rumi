#define _POSIX_C_SOURCE 200809L // clock_gettime

#include "geozl/coeffs.h"
#include "geozl/geozl.h"

#include "openzl/zl_compress.h"
#include "openzl/zl_compressor.h"
#include "openzl/zl_data.h"
#include "openzl/zl_decompress.h"
#include "openzl/zl_errors_types.h"
#include "openzl/zl_graph_api.h"
#include "openzl/zl_input.h"   // ZL_Input_numElts and friends
#include "openzl/codecs/zl_constant.h"   // ZL_GRAPH_CONSTANT
#include "openzl/codecs/zl_conversion.h" // ZL_NODE_CONVERT_*
#include "openzl/codecs/zl_delta.h"      // ZL_NODE_DELTA_INT
#include "openzl/codecs/zl_entropy.h"    // ZL_GRAPH_ENTROPY
#include "openzl/codecs/zl_field_lz.h"   // ZL_GRAPH_FIELD_LZ
#include "openzl/codecs/zl_generic.h"    // ZL_GRAPH_NUMERIC
#include "openzl/codecs/zl_illegal.h"    // ZL_GRAPH_ILLEGAL
#include "openzl/codecs/zl_sparse_num.h" // ZL_NODE_SPARSE_NUM_AUTO
#include "openzl/codecs/zl_store.h"      // ZL_GRAPH_STORE
#include "openzl/codecs/zl_tokenize.h"   // ZL_Compressor_registerTokenizeGraph
#include "openzl/codecs/zl_transpose.h"  // ZL_NODE_TRANSPOSE_SPLIT
#include "openzl/codecs/zl_zigzag.h"     // ZL_NODE_ZIGZAG
#include "openzl/codecs/zl_zstd.h"       // ZL_GRAPH_ZSTD

#include "common/fp.h"
#include "common/half.h"
#include "common/recipe_parse.h" // geozl_recipe_fail
#include "lossy/lossy_node.h"   // geozl_node_lossy
#include "lossy/lossy_recipe.h" // geozl_lossy_parse and friends

#include <float.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> // QueryPerformanceCounter
#endif

// The OpenZL 0.3 frame format, written for every recipe.
#define GEOZL_FORMAT_VERSION 27

// A method combines an optional predictor with a terminal, for example
// "planar>zigzag>entropy", and may start with "tokenize>". The full graph is:
//
//   [nodata] -> [quantizer] -> [tokenize] -> [predictor -> zigzag] -> terminal
//
// nodata runs before quantization. tokenize replaces each value by its index in
// a sorted table of the values present, so data with few distinct values, such
// as floats that came from an integer grid, reaches the predictor as small
// integers. Frames are self-describing on decode.

// ID and DELTA_1D do not use zigzag.
typedef enum {
  GEOZL_PRED_DELTA_W = 0,
  GEOZL_PRED_DELTA_N,
  GEOZL_PRED_PLANAR,
  GEOZL_PRED_MED,
  GEOZL_PRED_AVERAGE,
  GEOZL_PRED_WP_STATIC,
  GEOZL_PRED_DELTA_1D,
  GEOZL_PRED_ID,
  GEOZL_PRED_COUNT
} geozl_predictor;

// A terminal selects the layout and backend.
typedef enum {
  GEOZL_TERM_ENTROPY = 0, // adaptive FSE/Huffman
  GEOZL_TERM_FIELD_LZ,    // field-wise LZ over the numeric residual
  GEOZL_TERM_ZSTD,        // serialize, then zstd
  GEOZL_TERM_CATEGORICAL, // dispatch on the dominant symbol's share
  GEOZL_TERM_T_ENTROPY,   // transpose to lanes, entropy (shuffle + entropy)
  GEOZL_TERM_T_ZSTD,      // transpose to lanes, zstd (shuffle + zstd)
  GEOZL_TERM_PFOR,        // bit pack fixed blocks and patch exceptions
  GEOZL_TERM_LANES,       // byte lanes, PivCo or PFOR per lane
  GEOZL_TERM_SPARSE,      // sparse_num when one value dominates
  GEOZL_TERM_COUNT
} geozl_terminal;

// Dominant-symbol threshold measured on synthetic categorical fields.
#define GEOZL_CATEGORICAL_LZ 0.95

// Use sparse_num only when a value has a strict majority.
#define GEOZL_SPARSE_DOMINANT 0.5

static const char *pred_name(geozl_predictor p) {
  switch (p) {
  case GEOZL_PRED_DELTA_W:   return "delta_w";
  case GEOZL_PRED_DELTA_N:   return "delta_n";
  case GEOZL_PRED_PLANAR:    return "planar";
  case GEOZL_PRED_MED:       return "med";
  case GEOZL_PRED_AVERAGE:   return "average";
  case GEOZL_PRED_WP_STATIC: return "wp_static";
  case GEOZL_PRED_DELTA_1D:  return "delta_1d";
  case GEOZL_PRED_ID:        return "id";
  default:                   return "?";
  }
}

static const char *term_name(geozl_terminal t) {
  switch (t) {
  case GEOZL_TERM_ENTROPY:   return "entropy";
  case GEOZL_TERM_FIELD_LZ:  return "field_lz";
  case GEOZL_TERM_ZSTD:      return "zstd";
  case GEOZL_TERM_CATEGORICAL: return "categorical";
  case GEOZL_TERM_T_ENTROPY: return "transpose>entropy";
  case GEOZL_TERM_T_ZSTD:    return "transpose>zstd";
  case GEOZL_TERM_PFOR:      return "pfor";
  case GEOZL_TERM_LANES:     return "lanes";
  case GEOZL_TERM_SPARSE:    return "sparse";
  default:                   return "?";
  }
}

// Format a candidate recipe.
static void candidate_name(geozl_predictor p, geozl_terminal t, char *out,
                           size_t cap) {
  if (p == GEOZL_PRED_ID)
    snprintf(out, cap, "id>%s", term_name(t));
  else if (p == GEOZL_PRED_DELTA_1D)
    snprintf(out, cap, "delta_1d>%s", term_name(t));
  else
    snprintf(out, cap, "%s>zigzag>%s", pred_name(p), term_name(t));
}

// Match against candidate_name so parsing and formatting share one spelling.
static int parse_candidate(const char *name, geozl_predictor *outP,
                           geozl_terminal *outT) {
  if (name == NULL || name[0] == '\0')
    return -1;
  char buf[GEOZL_2D_NAME_MAX];
  for (int p = 0; p < GEOZL_PRED_COUNT; ++p) {
    for (int t = 0; t < GEOZL_TERM_COUNT; ++t) {
      candidate_name((geozl_predictor)p, (geozl_terminal)t, buf, sizeof(buf));
      if (strcmp(name, buf) == 0) {
        *outP = (geozl_predictor)p;
        *outT = (geozl_terminal)t;
        return 0;
      }
    }
  }
  return -1;
}

static ZL_NodeID predictor_node(ZL_Compressor *c, geozl_predictor p,
                                uint32_t width, uint32_t planes) {
  switch (p) {
  case GEOZL_PRED_DELTA_W:   return geozl_node_delta_w(c, width);
  case GEOZL_PRED_DELTA_N:   return geozl_node_delta_n(c, width, planes);
  case GEOZL_PRED_AVERAGE:   return geozl_node_average(c, width, planes);
  case GEOZL_PRED_WP_STATIC: return geozl_node_wp_static(c, width, planes);
  default:                   return ZL_NODE_ILLEGAL;
  }
}

// n == 0 is the id branch, a backend with no predictor in front of it.
static ZL_GraphID chain(ZL_Compressor *c, const ZL_NodeID *nodes, size_t n,
                        ZL_GraphID final) {
  if (n == 0)
    return final;
  if (n == 1)
    return ZL_Compressor_registerStaticGraph_fromNode1o(c, nodes[0], final);
  return ZL_Compressor_registerStaticGraph_fromPipelineNodes1o(c, nodes, n,
                                                               final);
}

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

// Select constant, field-LZ or entropy by the dominant symbol's share.
static ZL_Report geozl_categorical_fg(ZL_Graph *g, ZL_Edge *inputs[],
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
  else if ((double)hits > GEOZL_CATEGORICAL_LZ * (double)n)
    dst = ZL_GRAPH_FIELD_LZ;
  return ZL_Edge_setDestination(inputs[0], dst);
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

static ZL_GraphID lanes_graph(ZL_Compressor *c) {
  const ZL_NodeID node = geozl_node_lanes(c);
  if (!ZL_NodeID_isValid(node))
    return ZL_GRAPH_ILLEGAL;
  return ZL_Compressor_registerStaticGraph_fromNode(
      c, node, ZL_GRAPHLIST(ZL_GRAPH_ENTROPY, ZL_GRAPH_STORE));
}

// Select sparse_num for dominated streams.
static ZL_Report geozl_sparse_fg(ZL_Graph *g, ZL_Edge *inputs[],
                                 size_t nbInputs) {
  (void)nbInputs;
  const ZL_Input *in = ZL_Edge_getData(inputs[0]);
  const size_t n = ZL_Input_numElts(in);
  const size_t w = ZL_Input_eltWidth(in);
  const size_t hits = w == 1 ? dominant_count_u8(ZL_Input_ptr(in), n)
                             : dominant_count(ZL_Input_ptr(in), n, w);
  ZL_GraphID dst = w <= 2 ? ZL_GRAPH_ENTROPY : ZL_GRAPH_NUMERIC;
  if ((double)hits > GEOZL_SPARSE_DOMINANT * (double)n)
    dst = ZL_Graph_getCustomGraphs(g).graphids[0];
  return ZL_Edge_setDestination(inputs[0], dst);
}

// One candidate graph, or ZL_GRAPH_ILLEGAL if the pair does not apply.
static ZL_GraphID build_candidate(ZL_Compressor *c, geozl_predictor p,
                                  geozl_terminal t, uint32_t width,
                                  uint32_t planes, size_t eltWidth) {
  if (p == GEOZL_PRED_PLANAR && t == GEOZL_TERM_PFOR) {
    ZL_NodeID fused = geozl_node_planar_zigzag_pfor(c, width, planes);
    if (!ZL_NodeID_isValid(fused))
      return ZL_GRAPH_ILLEGAL;
    return ZL_Compressor_registerStaticGraph_fromNode1o(c, fused,
                                                         ZL_GRAPH_STORE);
  }
  if (p == GEOZL_PRED_PLANAR && t == GEOZL_TERM_LANES) {
    ZL_NodeID fused = geozl_node_planar_zigzag_lanes(c, width, planes);
    if (!ZL_NodeID_isValid(fused))
      return ZL_GRAPH_ILLEGAL;
    return ZL_Compressor_registerStaticGraph_fromNode(
        c, fused, ZL_GRAPHLIST(ZL_GRAPH_ENTROPY, ZL_GRAPH_STORE));
  }

  ZL_NodeID head[3];
  size_t n = 0;
  if (p == GEOZL_PRED_ID) {
    // no residual: the raw numeric stream feeds the terminal
  } else if (p == GEOZL_PRED_DELTA_1D) {
    head[n++] = ZL_NODE_DELTA_INT;
  } else if (p == GEOZL_PRED_PLANAR || p == GEOZL_PRED_MED) {
    ZL_NodeID fused = (p == GEOZL_PRED_PLANAR)
                          ? geozl_node_planar_zigzag(c, width, planes)
                          : geozl_node_med_zigzag(c, width, planes);
    if (!ZL_NodeID_isValid(fused))
      return ZL_GRAPH_ILLEGAL;
    head[n++] = fused;
  } else {
    ZL_NodeID pred = predictor_node(c, p, width, planes);
    if (!ZL_NodeID_isValid(pred))
      return ZL_GRAPH_ILLEGAL;
    head[n++] = pred;
    head[n++] = ZL_NODE_ZIGZAG;
  }

  switch (t) {
  case GEOZL_TERM_ENTROPY:
    // ZL_GRAPH_ENTROPY takes 1 or 2 bytes, and wider would fail every compress.
    if (eltWidth > 2)
      return ZL_GRAPH_ILLEGAL;
    return chain(c, head, n, ZL_GRAPH_ENTROPY);
  case GEOZL_TERM_FIELD_LZ:
    return chain(c, head, n, ZL_GRAPH_FIELD_LZ);
  case GEOZL_TERM_ZSTD:
    head[n++] = ZL_NODE_CONVERT_NUM_TO_SERIAL;
    return chain(c, head, n, ZL_GRAPH_ZSTD);
  case GEOZL_TERM_CATEGORICAL: {
    // The entropy arm takes 1 or 2 bytes and the other two take any width, so
    // without this the terminal would apply or not by what the tile happens to
    // hold. Numeric in, no transpose, so no conversion node ahead of it.
    if (eltWidth > 2)
      return ZL_GRAPH_ILLEGAL;
    static const ZL_Type in_mask = ZL_Type_numeric;
    static const ZL_GraphID used[3] = {ZL_GRAPH_CONSTANT, ZL_GRAPH_FIELD_LZ,
                                       ZL_GRAPH_ENTROPY};
    ZL_FunctionGraphDesc desc = {0};
    desc.name = "geozl_categorical";
    desc.graph_f = geozl_categorical_fg;
    desc.inputTypeMasks = &in_mask;
    desc.nbInputs = 1;
    desc.customGraphs = used;
    desc.nbCustomGraphs = 3;
    ZL_GraphID fg = ZL_Compressor_registerFunctionGraph(c, &desc);
    if (!ZL_GraphID_isValid(fg))
      return ZL_GRAPH_ILLEGAL;
    return chain(c, head, n, fg);
  }
  case GEOZL_TERM_SPARSE: {
    // Run lengths and literals use OpenZL's numeric graph.
    static const ZL_Type in_mask = ZL_Type_numeric;
    const ZL_GraphID used[3] = {
        ZL_Compressor_registerStaticGraph_fromNode(
            c, ZL_NODE_SPARSE_NUM_AUTO,
            ZL_GRAPHLIST(ZL_GRAPH_NUMERIC, ZL_GRAPH_NUMERIC)),
        ZL_GRAPH_ENTROPY, ZL_GRAPH_NUMERIC};
    if (!ZL_GraphID_isValid(used[0]))
      return ZL_GRAPH_ILLEGAL;
    ZL_FunctionGraphDesc desc = {0};
    desc.name = "geozl_sparse";
    desc.graph_f = geozl_sparse_fg;
    desc.inputTypeMasks = &in_mask;
    desc.nbInputs = 1;
    desc.customGraphs = used;
    desc.nbCustomGraphs = 3;
    ZL_GraphID sg = ZL_Compressor_registerFunctionGraph(c, &desc);
    if (!ZL_GraphID_isValid(sg))
      return ZL_GRAPH_ILLEGAL;
    return chain(c, head, n, sg);
  }
  case GEOZL_TERM_T_ENTROPY:
  case GEOZL_TERM_T_ZSTD: {
    // transpose to byte lanes, every lane to one backend
    if (eltWidth < 2 || eltWidth > 8)
      return ZL_GRAPH_ILLEGAL;
    ZL_GraphID back = t == GEOZL_TERM_T_ZSTD ? ZL_GRAPH_ZSTD : ZL_GRAPH_ENTROPY;
    if (!ZL_GraphID_isValid(back))
      return ZL_GRAPH_ILLEGAL;
    ZL_GraphID tg = ZL_Compressor_registerTransposeSplitGraph(c, back);
    if (!ZL_GraphID_isValid(tg))
      return ZL_GRAPH_ILLEGAL;
    head[n++] = ZL_NODE_CONVERT_NUM_TO_STRUCT_LE;
    return chain(c, head, n, tg);
  }
  case GEOZL_TERM_LANES: {
    if (eltWidth != 1 && eltWidth != 2 && eltWidth != 4 && eltWidth != 8)
      return ZL_GRAPH_ILLEGAL;
    ZL_GraphID pg = lanes_graph(c);
    if (!ZL_GraphID_isValid(pg))
      return ZL_GRAPH_ILLEGAL;
    return chain(c, head, n, pg);
  }
  case GEOZL_TERM_PFOR: {
    ZL_NodeID nd = geozl_node_pfor(c);
    if (!ZL_NodeID_isValid(nd))
      return ZL_GRAPH_ILLEGAL;
    head[n++] = nd;
    return chain(c, head, n, ZL_GRAPH_STORE);
  }
  default:
    return ZL_GRAPH_ILLEGAL;
  }
}

// Add optional tokenize, quantizer and nodata stages around a candidate.
static ZL_GraphID build_graph(ZL_Compressor *c, geozl_predictor p,
                                 geozl_terminal t, int tokenize,
                                 uint32_t width, uint32_t planes,
                                 size_t eltWidth,
                                 const geozl_lossy_plan *plan, int dtype,
                                 int nodataMode, uint64_t nodataBits,
                                 double guardRadius) {
  // Indices use 1, 2 or 4 bytes depending on the tile. Check the widest
  // possible width, and refuse transpose because indices may be 1 byte.
  size_t candWidth = eltWidth;
  if (tokenize) {
    if (t == GEOZL_TERM_T_ENTROPY || t == GEOZL_TERM_T_ZSTD)
      return ZL_GRAPH_ILLEGAL;
    candWidth = eltWidth < 4 ? eltWidth : 4;
  }
  ZL_GraphID sel = build_candidate(c, p, t, width, planes, candWidth);
  if (!ZL_GraphID_isValid(sel))
    return ZL_GRAPH_ILLEGAL;

  if (tokenize) {
    // Output 0 is the table sorted by unsigned bit pattern, output 1 the
    // indices. Close values of one sign get close indices, not across zero.
    sel = ZL_Compressor_registerTokenizeGraph(c, ZL_Type_numeric, true,
                                              ZL_GRAPH_NUMERIC, sel);
    if (!ZL_GraphID_isValid(sel))
      return ZL_GRAPH_ILLEGAL;
  }

  if (plan->family != GEOZL_LOSSY_NONE) {
    ZL_NodeID q = geozl_node_lossy(c, plan, dtype);
    if (!ZL_NodeID_isValid(q))
      return ZL_GRAPH_ILLEGAL;
    sel = ZL_Compressor_registerStaticGraph_fromNode1o(c, q, sel);
    if (!ZL_GraphID_isValid(sel))
      return ZL_GRAPH_ILLEGAL;
  }

  if (nodataMode == GEOZL_NODATA_NONE)
    return sel;

  // The sentinel arrives as 64 bits whatever the sample width, so cut it down
  // to the bits an element actually holds before it reaches the header.
  uint64_t bits = 0;
  if (nodataMode == GEOZL_NODATA_VALUE)
    bits = (eltWidth == 8)
               ? nodataBits
               : (nodataBits & (((uint64_t)1 << (8 * eltWidth)) - 1));

  ZL_NodeID nd = geozl_node_nodata(c, width, (geozl_nodata_mode)nodataMode,
                                   bits, dtype, guardRadius);
  if (!ZL_NodeID_isValid(nd))
    return ZL_GRAPH_ILLEGAL;
  // Outcome 0 is the raster and carries on down the recipe, outcome 1 is the
  // mask.
  return ZL_Compressor_registerStaticGraph_fromNode(
      c, nd, ZL_GRAPHLIST(sel, ZL_GRAPH_COMPRESS_GENERIC));
}

// OpenZL error strings must be copied before their owner is freed.
typedef enum { ERR_NONE, ERR_COMPRESSOR, ERR_CCTX } err_owner;

static void copy_err(char *dst, size_t cap, const char *src) {
  if (dst == NULL || cap == 0)
    return;
  if (src == NULL) {
    dst[0] = '\0';
    return;
  }
  size_t n = strlen(src);
  if (n >= cap)
    n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

static int is_blank(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

// Append n bytes of s at *len with every run of blanks as one space.
static void append(char *dst, size_t cap, size_t *len, const char *s,
                   size_t n) {
  for (size_t i = 0; i < n && *len + 1 < cap; ++i) {
    if (!is_blank(s[i]))
      dst[(*len)++] = s[i];
    else if (*len != 0 && dst[*len - 1] != ' ')
      dst[(*len)++] = ' ';
  }
  dst[*len] = '\0';
}

static int skip(const char **s, const char *end, const char *prefix) {
  const size_t n = strlen(prefix);
  if ((size_t)(end - *s) < n || memcmp(*s, prefix, n) != 0)
    return 0;
  *s += n;
  return 1;
}

// Drop tail from the end of [s, *end) with the blanks and colons before it.
static void cut_tail(const char *s, const char **end, const char *tail) {
  const size_t n = strlen(tail);
  if ((size_t)(*end - s) < n || memcmp(*end - n, tail, n) != 0)
    return;
  *end -= n;
  while (*end > s && (is_blank((*end)[-1]) || (*end)[-1] == ':'))
    --*end;
}

static int contains(const char *s, const char *end, const char *needle,
                    size_t n) {
  for (; (size_t)(end - s) >= n; ++s)
    if (memcmp(s, needle, n) == 0)
      return 1;
  return 0;
}

// OpenZL's context string is a "Code:" line and a "Message:" that may span
// lines, then optional graph, node and transform lines and a stack trace with
// build paths (common/errors.c). Keep the code, the message when it says
// something and the node name, on one line.
static void zl_err(char *dst, size_t cap, ZL_Report r, const char *ctx) {
  static const char *const fields[] = {"\nGraph ID: ", "\nNode name: ",
                                       "\nNode ID: ", "\nTransform ID: ",
                                       "\nStack Trace:"};
  if (dst == NULL || cap == 0)
    return;
  const char *code = ZL_ErrorCode_toString(ZL_errorCode(r));
  size_t len = 0;
  dst[0] = '\0';
  append(dst, cap, &len, code, strlen(code));
  // Any other text says the error belongs to another context.
  const char *msg = ctx != NULL && strncmp(ctx, "Code: ", 6) == 0
                        ? strstr(ctx, "\nMessage: ")
                        : NULL;
  if (msg == NULL)
    return;
  msg += strlen("\nMessage: ");
  const char *end = msg + strlen(msg);
  for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
    const char *f = strstr(msg, fields[i]);
    if (f != NULL && f < end)
      end = f;
  }
  const char *node = strstr(end, "\nNode name: ");

  // OpenZL labels an error as it travels up, and a converted static error
  // repeats the code ahead of its format string.
  int format = 0;
  for (;;) {
    while (msg < end && is_blank(*msg))
      ++msg;
    const char *at = msg;
    if (skip(&msg, end, "Converting static error:")) {
      format = 1;
      continue;
    }
    if (skip(&msg, end, "Attaching to pre-existing error:") ||
        skip(&msg, end, "Forwarding error:") ||
        skip(&msg, end, "Unconditional failure:"))
      continue;
    if (skip(&msg, end, code) && msg < end && *msg == ':') {
      ++msg;
      continue;
    }
    msg = at;
    break;
  }
  while (end > msg && is_blank(end[-1]))
    --end;
  // The format string is unexpanded, mostly "...: <code>: %s" with nothing for
  // the %s.
  if (format) {
    cut_tail(msg, &end, "%s");
    cut_tail(msg, &end, code);
    if (end > msg && memchr(msg, '%', (size_t)(end - msg)) != NULL)
      end = msg;
  }
  // snprintf spells a missing message "(null)".
  if (end - msg == 6 && memcmp(msg, "(null)", 6) == 0)
    end = msg;
  if (msg < end) {
    append(dst, cap, &len, ": ", 2);
    append(dst, cap, &len, msg, (size_t)(end - msg));
  }
  if (node != NULL) {
    node += strlen("\nNode name: ");
    const size_t n = strcspn(node, "\n");
    if (n != 0 && !contains(msg, end, node, n)) {
      append(dst, cap, &len, " (node ", 7);
      append(dst, cap, &len, node, n);
      append(dst, cap, &len, ")", 1);
    }
  }
}

// The alignment OpenZL wants for a numeric buffer of this width.
static size_t numeric_align(size_t eltWidth) {
  switch (eltWidth) {
  case 2:  return _Alignof(uint16_t);
  case 4:  return _Alignof(uint32_t);
  case 8:  return _Alignof(uint64_t);
  default: return 1;
  }
}

// OpenZL reads src even for an empty stream, so a NULL one points here. A
// uint64_t is aligned for every element width.
static const uint64_t empty_src = 0;

// Refuse a src OpenZL would dereference, overflow or fail to wrap, and give an
// empty NULL one a pointer. eltWidth is 1, 2, 4 or 8.
static int src_refused(const void **src, size_t numElts, size_t eltWidth,
                       char *errCtx, size_t errCtxSize) {
  if (*src == NULL && numElts != 0)
    return geozl_recipe_fail(errCtx, errCtxSize,
                             "src is NULL but numElts is %zu", numElts);
  if (numElts > SIZE_MAX / eltWidth)
    return geozl_recipe_fail(errCtx, errCtxSize,
                             "%zu samples of %zu bytes overflow size_t",
                             numElts, eltWidth);
  if (*src == NULL)
    *src = &empty_src;
  // ZL_TypedRef_createNumeric returns NULL for a misaligned buffer, which reads
  // as an allocation failure, and a lossy fit reads src before that.
  if ((uintptr_t)*src % numeric_align(eltWidth) != 0)
    return geozl_recipe_fail(errCtx, errCtxSize,
                             "src is not aligned to its %zu-byte samples",
                             eltWidth);
  return 0;
}

// Reusable compressor and its fixed sample metadata. pred and width let a
// compress refuse a tile the predictor cannot read before OpenZL runs.
struct geozl_2d_graph_s {
  ZL_Compressor *c;
  ZL_CCtx *cctx;
  geozl_lossy_plan plan;
  size_t eltWidth;
  int dtype;
  int nodataMode;
  uint64_t nodataBits;
  geozl_predictor pred;
  uint32_t width;
};

GEOZL_API void geozl_2d_graph_close_c(geozl_2d_graph *g) {
  if (g == NULL)
    return;
  if (g->cctx != NULL)
    ZL_CCtx_free(g->cctx);
  if (g->c != NULL)
    ZL_Compressor_free(g->c);
  free(g);
}

// Read the sentinel without implementation-defined unsigned-to-signed casts.
static double sentinel_value(int dtype, uint64_t bits) {
  const size_t w = geozl_dtype_width(dtype);
  const uint64_t sign = (uint64_t)1 << (8 * w - 1);
  switch (dtype) {
  case GEOZL_DT_I8:
  case GEOZL_DT_I16:
  case GEOZL_DT_I32:
  case GEOZL_DT_I64:
    return (double)(bits & (sign - 1)) - ((bits & sign) ? (double)sign : 0.0);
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

// Build a graph and bind its context. src resolves lossy parameters. On failure,
// *out is NULL. checksum == 0 disables both frame checksums.
static ZL_Report graph_open(geozl_2d_graph **out, const char *method,
                            uint32_t width, uint32_t planes,
                            const char *error, int dtype,
                            int nodataMode, uint64_t nodataBits,
                            const void *src, size_t numElts, size_t eltWidth,
                            int checksum, char *errCtx, size_t errCtxSize) {
  const int has_err = errCtx != NULL && errCtxSize != 0;
  geozl_2d_graph *e;
  *out = NULL;

  // ZL_TypedRef_createNumeric only returns NULL, so an unsupported width would
  // otherwise be reported as an allocation failure.
  if (eltWidth != 1 && eltWidth != 2 && eltWidth != 4 && eltWidth != 8) {
    if (has_err)
      snprintf(errCtx, errCtxSize,
               "eltWidth %zu, an OpenZL numeric stream is 1, 2, 4 or 8",
               eltWidth);
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }
  if (src_refused(&src, numElts, eltWidth, errCtx, errCtxSize))
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);

  // Every quantizer indexes tables by this.
  if (!GEOZL_DT_OK(dtype)) {
    if (has_err)
      snprintf(errCtx, errCtxSize,
               "dtype %d is outside the geozl_dtype codes, which run 0 to %d",
               dtype, (int)GEOZL_DT_F64);
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }

  if (geozl_nodata_refused(nodataMode, dtype, errCtx, errCtxSize))
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  // The node reads the sentinel at the dtype, and refuses every tile otherwise.
  if (nodataMode == GEOZL_NODATA_VALUE &&
      geozl_dtype_width(dtype) != eltWidth) {
    geozl_recipe_fail(errCtx, errCtxSize,
                      "nodata value mode reads samples as dtype %d, a "
                      "%zu-byte type, but eltWidth is %zu",
                      dtype, geozl_dtype_width(dtype), eltWidth);
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }

  // Report unknown names separately from recipes unsupported at this width.
  static const char tokenizePrefix[] = "tokenize>";
  const size_t tokenizeLen = sizeof(tokenizePrefix) - 1;
  const int tokenize =
      method != NULL && strncmp(method, tokenizePrefix, tokenizeLen) == 0;
  geozl_predictor pred;
  geozl_terminal term;
  if (parse_candidate(tokenize ? method + tokenizeLen : method, &pred,
                      &term) != 0) {
    if (has_err)
      snprintf(errCtx, errCtxSize, "unknown method \"%s\"",
               method != NULL ? method : "(null)");
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }

  // Resolve once so compress and benchmark use the same parameters.
  geozl_lossy_recipe recipe;
  geozl_lossy_plan plan;
  if (geozl_lossy_parse(error, &recipe, errCtx, errCtxSize) != 0)
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  // The fit and the scans read src as dtype. A lossless path does not, and
  // Python passes dtype 0 for a lossless dtype that has no code.
  if (recipe.family != GEOZL_LOSSY_NONE &&
      geozl_dtype_width(dtype) != eltWidth) {
    copy_err(errCtx, errCtxSize, "dtype width is not eltWidth");
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }
  // The nodata node takes a declared sentinel out before the quantizer, so the
  // grid is cut without it, as later tiles are checked without it.
  const int ignoreValue = nodataMode == GEOZL_NODATA_VALUE;
  if (geozl_lossy_fit(&recipe, src, dtype, width, numElts, ignoreValue,
                      nodataBits, errCtx, errCtxSize) != 0 ||
      geozl_lossy_resolve(&recipe, src, dtype, numElts, ignoreValue, nodataBits,
                          &plan, errCtx, errCtxSize) != 0)
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);

  e = calloc(1, sizeof(*e));
  if (e == NULL) {
    copy_err(errCtx, errCtxSize, "out of memory for the graph");
    return ZL_returnError(ZL_ErrorCode_allocation);
  }
  e->plan = plan;
  e->eltWidth = eltWidth;
  e->dtype = dtype;
  e->nodataMode = nodataMode;
  e->nodataBits = nodataBits;
  e->pred = pred;
  e->width = width;

  e->c = ZL_Compressor_create();
  if (e->c == NULL) {
    copy_err(errCtx, errCtxSize, "out of memory for the compressor");
    free(e);
    return ZL_returnError(ZL_ErrorCode_allocation);
  }

  ZL_Report r;
  err_owner owner = ERR_NONE;

  const uint64_t sentinelBits =
      (eltWidth == 8) ? nodataBits
                      : (nodataBits & (((uint64_t)1 << (8 * eltWidth)) - 1));
  // A NaN hole has no neighbourhood for a bound to reach, so its radius only
  // says whether the path is lossless.
  const double radius =
      nodataMode == GEOZL_NODATA_NAN
          ? (recipe.family == GEOZL_LOSSY_NONE ? 0.0 : GEOZL_F64_INF)
          : geozl_lossy_guard_radius(&recipe,
                                     sentinel_value(dtype, sentinelBits));
  ZL_GraphID g = build_graph(e->c, pred, term, tokenize, width, planes,
                             eltWidth, &plan, dtype, nodataMode, nodataBits,
                             radius);
  if (!ZL_GraphID_isValid(g)) {
    if (has_err) {
      if (tokenize)
        snprintf(errCtx, errCtxSize,
                 "method \"%s\" does not apply to tokenize indices", method);
      else
        snprintf(errCtx, errCtxSize,
                 "method \"%s\" does not apply to %zu-byte elements; the "
                 "transpose terminals need 2 to 8, entropy needs 1 or 2, "
                 "categorical needs 1 or 2, and lanes needs 1, 2, 4 or 8",
                 method, eltWidth);
    }
    r = ZL_returnError(ZL_ErrorCode_graph_invalid);
    goto fail;
  }
  r = ZL_Compressor_selectStartingGraphID(e->c, g);
  if (ZL_isError(r)) {
    owner = ERR_COMPRESSOR;
    goto fail;
  }

  e->cctx = ZL_CCtx_create();
  if (e->cctx == NULL) {
    copy_err(errCtx, errCtxSize, "out of memory for the compression context");
    r = ZL_returnError(ZL_ErrorCode_allocation);
    goto fail;
  }
  // refCompressor resets any parameter already set, so it goes first.
  r = ZL_CCtx_refCompressor(e->cctx, e->c);
  if (ZL_isError(r)) {
    owner = ERR_CCTX;
    goto fail;
  }
  // OpenZL clears CCtx parameters after each session, and the bench runs many.
  r = ZL_CCtx_setParameter(e->cctx, ZL_CParam_stickyParameters, 1);
  if (ZL_isError(r)) {
    owner = ERR_CCTX;
    goto fail;
  }
  r = ZL_CCtx_setParameter(e->cctx, ZL_CParam_formatVersion,
                           GEOZL_FORMAT_VERSION);
  if (ZL_isError(r)) {
    owner = ERR_CCTX;
    goto fail;
  }
  if (!checksum || plan.family != GEOZL_LOSSY_NONE) {
    r = ZL_CCtx_setParameter(e->cctx, ZL_CParam_contentChecksum,
                             ZL_TernaryParam_disable);
    if (ZL_isError(r)) {
      owner = ERR_CCTX;
      goto fail;
    }
  }
  if (!checksum) {
    r = ZL_CCtx_setParameter(e->cctx, ZL_CParam_compressedChecksum,
                             ZL_TernaryParam_disable);
    if (ZL_isError(r)) {
      owner = ERR_CCTX;
      goto fail;
    }
  }
  *out = e;
  return ZL_returnSuccess();

fail:
  if (owner == ERR_CCTX)
    zl_err(errCtx, errCtxSize, r, ZL_CCtx_getErrorContextString(e->cctx, r));
  else if (owner == ERR_COMPRESSOR)
    zl_err(errCtx, errCtxSize, r, ZL_Compressor_getErrorContextString(e->c, r));
  geozl_2d_graph_close_c(e);
  return r;
}

// Compress once with a prepared graph.
static ZL_Report graph_run(geozl_2d_graph *e, const void *src, size_t numElts,
                           const void *coeffs, size_t coeffsSize, void *dst,
                           size_t dstCapacity, size_t *outSize, char *errCtx,
                           size_t errCtxSize) {
  if (e == NULL) {
    copy_err(errCtx, errCtxSize, "the graph is NULL");
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }
  if (src_refused(&src, numElts, e->eltWidth, errCtx, errCtxSize))
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  if (dst == NULL && dstCapacity != 0) {
    geozl_recipe_fail(errCtx, errCtxSize,
                      "dst is NULL but dstCapacity is %zu", dstCapacity);
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }
  // A 2D predictor fails on a partial row, and OpenZL only names the node. 0 and
  // a width past the tile are one row (common/raster.h).
  if (e->pred != GEOZL_PRED_ID && e->pred != GEOZL_PRED_DELTA_1D &&
      e->width != 0 && e->width <= numElts && numElts % e->width != 0) {
    geozl_recipe_fail(errCtx, errCtxSize,
                      "%zu samples do not divide into rows of %u", numElts,
                      (unsigned)e->width);
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }
  if (e->pred != GEOZL_PRED_ID && e->pred != GEOZL_PRED_DELTA_1D &&
      (e->width == 0 || e->width > numElts) && numElts > UINT32_MAX) {
    geozl_recipe_fail(errCtx, errCtxSize,
                      "a row holds at most %u samples, and this one is %zu",
                      (unsigned)UINT32_MAX, numElts);
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }
  if (e->plan.family != GEOZL_LOSSY_NONE) {
    const int ignoreValue = e->nodataMode == GEOZL_NODATA_VALUE;
    if (geozl_lossy_check_domain(&e->plan, src, e->dtype, numElts,
                                 ignoreValue, e->nodataBits, errCtx,
                                 errCtxSize) != 0)
      return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }
  if ((coeffs == NULL) != (coeffsSize == 0) ||
      (coeffs != NULL &&
       geozl_coeffs_parse(coeffs, coeffsSize, NULL, 0, NULL, 0, NULL, NULL) !=
           0)) {
    copy_err(errCtx, errCtxSize, "coefficients are not a valid blob");
    return ZL_returnError(ZL_ErrorCode_parameter_invalid);
  }
  ZL_TypedRef *in = ZL_TypedRef_createNumeric(src, e->eltWidth, numElts);
  if (in == NULL) {
    if (errCtx != NULL && errCtxSize != 0)
      snprintf(errCtx, errCtxSize, "could not wrap src as a numeric stream");
    return ZL_returnError(ZL_ErrorCode_allocation);
  }
  // OpenZL clears the comment when compression finishes. Keep the add and
  // compress calls adjacent so an early return cannot retain it.
  if (coeffs != NULL) {
    ZL_Report cr = ZL_CCtx_addHeaderComment(e->cctx, coeffs, coeffsSize);
    if (ZL_isError(cr)) {
      zl_err(errCtx, errCtxSize, cr, ZL_CCtx_getErrorContextString(e->cctx, cr));
      ZL_TypedRef_free(in);
      return cr;
    }
  }
  ZL_Report r = ZL_CCtx_compressTypedRef(e->cctx, dst, dstCapacity, in);
  ZL_TypedRef_free(in);
  if (ZL_isError(r))
    zl_err(errCtx, errCtxSize, r, ZL_CCtx_getErrorContextString(e->cctx, r));
  else if (outSize != NULL)
    *outSize = ZL_validResult(r);
  return r;
}

GEOZL_API int geozl_2d_graph_open_c(geozl_2d_graph **out, const char *method,
                                    uint32_t width, uint32_t planes,
                                    const char *error,
                                    int dtype, int nodataMode,
                                    uint64_t nodataBits, const void *src,
                                    size_t numElts, size_t eltWidth,
                                    char *errCtx, size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (out == NULL) {
    copy_err(errCtx, errCtxSize,
             "out is NULL, there is nowhere to put the graph");
    return (int)ZL_ErrorCode_parameter_invalid;
  }
  ZL_Report r =
      graph_open(out, method, width, planes, error, dtype, nodataMode, nodataBits, src,
                 numElts, eltWidth, 1, errCtx, errCtxSize);
  return ZL_isError(r) ? (int)ZL_errorCode(r) : 0;
}

GEOZL_API int geozl_2d_compress_graph_c(geozl_2d_graph *g, const void *src,
                                        size_t numElts, void *dst,
                                        size_t dstCapacity, size_t *outSize,
                                        char *errCtx, size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (outSize != NULL)
    *outSize = 0;
  ZL_Report r = graph_run(g, src, numElts, NULL, 0, dst, dstCapacity, outSize,
                          errCtx, errCtxSize);
  return ZL_isError(r) ? (int)ZL_errorCode(r) : 0;
}

GEOZL_API int geozl_2d_compress_coeffs_c(geozl_2d_graph *g, const void *src,
                                         size_t numElts, const void *coeffs,
                                         size_t coeffsSize, void *dst,
                                         size_t dstCapacity, size_t *outSize,
                                         char *errCtx, size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (outSize != NULL)
    *outSize = 0;
  ZL_Report r = graph_run(g, src, numElts, coeffs, coeffsSize, dst, dstCapacity,
                          outSize, errCtx, errCtxSize);
  return ZL_isError(r) ? (int)ZL_errorCode(r) : 0;
}

GEOZL_API int geozl_2d_frame_coeffs_c(const void *frame, size_t frameSize,
                                      void *dst, size_t dstCapacity,
                                      size_t *outSize) {
  if (outSize != NULL)
    *outSize = 0;
  if (frame == NULL && frameSize != 0)
    return (int)ZL_ErrorCode_parameter_invalid;
  ZL_FrameInfo *fi = ZL_FrameInfo_create(frame, frameSize);
  if (fi == NULL)
    return (int)ZL_ErrorCode_corruption;

  // A frame older than the header comment cannot carry coefficients, and
  // GeoZL reads only current frames, so it is refused by its own code.
  ZL_Report fv = ZL_FrameInfo_getFormatVersion(fi);
  if (ZL_isError(fv) || ZL_validResult(fv) < GEOZL_COEFFS_FORMAT_MIN) {
    ZL_FrameInfo_free(fi);
    return ZL_isError(fv) ? (int)ZL_errorCode(fv)
                          : (int)ZL_ErrorCode_formatVersion_unsupported;
  }

  ZL_RESULT_OF(ZL_Comment) cr = ZL_FrameInfo_getComment(fi);
  int rc;
  if (ZL_RES_isError(cr)) {
    rc = (int)ZL_RES_code(cr);
  } else {
    ZL_Comment cm = ZL_RES_value(cr);
    int parsed = cm.size == 0
                     ? 1
                     : geozl_coeffs_parse(cm.data, cm.size, NULL, 0, NULL, 0,
                                          NULL, NULL);
    if (parsed == 1) {
      rc = -1;
    } else if (parsed != 0) {
      rc = (int)ZL_ErrorCode_corruption;
    } else if (outSize != NULL && dst == NULL) {
      *outSize = cm.size;
      rc = 0;
    } else if (dst == NULL || dstCapacity < cm.size) {
      rc = (int)ZL_ErrorCode_dstCapacity_tooSmall;
    } else {
      memcpy(dst, cm.data, cm.size);
      if (outSize != NULL)
        *outSize = cm.size;
      rc = 0;
    }
  }
  ZL_FrameInfo_free(fi);
  return rc;
}

GEOZL_API int geozl_2d_compress_c(const char *method, uint32_t width,
                                  uint32_t planes,
                                  const char *error, int dtype, int nodataMode,
                                  uint64_t nodataBits, const void *src,
                                  size_t numElts, size_t eltWidth, void *dst,
                                  size_t dstCapacity, size_t *outSize,
                                  char *errCtx, size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (outSize != NULL)
    *outSize = 0;

  geozl_2d_graph *e;
  ZL_Report r = graph_open(&e, method, width, planes, error, dtype, nodataMode,
                           nodataBits, src, numElts, eltWidth, 1, errCtx,
                           errCtxSize);
  if (!ZL_isError(r)) {
    r = graph_run(e, src, numElts, NULL, 0, dst, dstCapacity, outSize, errCtx,
                  errCtxSize);
    geozl_2d_graph_close_c(e);
  }
  return ZL_isError(r) ? (int)ZL_errorCode(r) : 0;
}

GEOZL_API int geozl_2d_frame_dsize_c(const void *frame, size_t frameSize,
                                     size_t *outSize) {
  if (outSize != NULL)
    *outSize = 0;
  if (frame == NULL && frameSize != 0)
    return (int)ZL_ErrorCode_parameter_invalid;
  ZL_Report r = ZL_getDecompressedSize(frame, frameSize);
  if (ZL_isError(r))
    return (int)ZL_errorCode(r);
  if (outSize != NULL)
    *outSize = ZL_validResult(r);
  return 0;
}

// OpenZL bounds a frame by its input when store on expansion is on, which
// GeoZL never turns off. The frame header grows by the comment and its length,
// which OpenZL budgets as 4 bytes.
GEOZL_API size_t geozl_2d_compress_bound_c(size_t srcSize, size_t coeffsSize) {
  if (srcSize > SIZE_MAX / 4 || coeffsSize > SIZE_MAX / 4)
    return 0;
  return ZL_compressBound(srcSize) + (coeffsSize == 0 ? 0 : 4 + coeffsSize);
}

typedef struct {
  ZL_DCtx *dctx;
} geozl_decoder;

static void decoder_close(geozl_decoder *d) {
  if (d->dctx != NULL)
    ZL_DCtx_free(d->dctx);
  d->dctx = NULL;
}

// verify == 0 skips checksum verification.
static ZL_Report decoder_open(geozl_decoder *d, int verify, char *errCtx,
                              size_t errCtxSize) {
  d->dctx = ZL_DCtx_create();
  if (d->dctx == NULL) {
    copy_err(errCtx, errCtxSize, "out of memory for the decompression context");
    return ZL_returnError(ZL_ErrorCode_allocation);
  }

  ZL_Report r = geozl_register_decoders(d->dctx);
  if (ZL_isError(r))
    goto fail;
  if (!verify) {
    // Same session reset as the CCtx above.
    r = ZL_DCtx_setParameter(d->dctx, ZL_DParam_stickyParameters, 1);
    if (ZL_isError(r))
      goto fail;
    r = ZL_DCtx_setParameter(d->dctx, ZL_DParam_checkCompressedChecksum,
                             ZL_TernaryParam_disable);
    if (ZL_isError(r))
      goto fail;
    r = ZL_DCtx_setParameter(d->dctx, ZL_DParam_checkContentChecksum,
                             ZL_TernaryParam_disable);
    if (ZL_isError(r))
      goto fail;
  }
  return ZL_returnSuccess();

fail:
  zl_err(errCtx, errCtxSize, r, ZL_DCtx_getErrorContextString(d->dctx, r));
  decoder_close(d);
  return r;
}

static ZL_Report decoder_run(geozl_decoder *d, const void *frame,
                             size_t frameSize, void *dst, size_t dstCapacity,
                             size_t *outSize, char *errCtx, size_t errCtxSize) {
  // Our frames carry a single numeric output; ZL_DCtx_decompress only returns
  // serial, so the typed variant is required. dst must be aligned to the
  // element width.
  ZL_OutputInfo info;
  ZL_Report r =
      ZL_DCtx_decompressTyped(d->dctx, &info, dst, dstCapacity, frame,
                              frameSize);
  if (ZL_isError(r))
    zl_err(errCtx, errCtxSize, r, ZL_DCtx_getErrorContextString(d->dctx, r));
  else if (outSize != NULL)
    *outSize = (size_t)info.decompressedByteSize;
  return r;
}

GEOZL_API int geozl_2d_decompress_c(const void *frame, size_t frameSize,
                                    void *dst, size_t dstCapacity,
                                    size_t *outSize, int verify, char *errCtx,
                                    size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (outSize != NULL)
    *outSize = 0;
  if (frame == NULL && frameSize != 0) {
    geozl_recipe_fail(errCtx, errCtxSize, "frame is NULL but frameSize is %zu",
                      frameSize);
    return (int)ZL_ErrorCode_parameter_invalid;
  }
  if (dst == NULL && dstCapacity != 0) {
    geozl_recipe_fail(errCtx, errCtxSize,
                      "dst is NULL but dstCapacity is %zu", dstCapacity);
    return (int)ZL_ErrorCode_parameter_invalid;
  }
  // OpenZL decodes into a buffer of its own for a NULL dst and then drops it,
  // so a frame with samples would report success.
  uint64_t none;
  if (dst == NULL)
    dst = &none;

  geozl_decoder d;
  ZL_Report r = decoder_open(&d, verify, errCtx, errCtxSize);
  if (!ZL_isError(r)) {
    r = decoder_run(&d, frame, frameSize, dst, dstCapacity, outSize, errCtx,
                    errCtxSize);
    decoder_close(&d);
  }
  return ZL_isError(r) ? (int)ZL_errorCode(r) : 0;
}

#ifdef _WIN32
// The Windows C runtime has no clock_gettime.
static double now_sec(void) {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart / (double)f.QuadPart;
}
#else
static double now_sec(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
#endif

// Fall back to the run mean when one repetition is below clock resolution.
static double best_or_mean(double best, double run, size_t reps) {
  return best > 0.0 ? best : run / (double)reps;
}

GEOZL_API int geozl_2d_bench_c(const char *method, uint32_t width,
                               uint32_t planes,
                               const char *error, int dtype, int nodataMode,
                               uint64_t nodataBits, const void *src,
                               size_t numElts, size_t eltWidth, size_t reps,
                               int checksum, int verify, size_t *compSize,
                               double *encSec, double *decSec, char *errCtx,
                               size_t errCtxSize) {
  const int has_err = errCtx != NULL && errCtxSize != 0;
  if (has_err)
    errCtx[0] = '\0';

  if (reps == 0) {
    if (has_err)
      snprintf(errCtx, errCtxSize, "reps is 0, there is nothing to time");
    return (int)ZL_ErrorCode_parameter_invalid;
  }

  geozl_2d_graph *enc;
  ZL_Report r = graph_open(&enc, method, width, planes, error, dtype, nodataMode,
                           nodataBits, src, numElts, eltWidth, checksum,
                           errCtx, errCtxSize);
  if (ZL_isError(r))
    return (int)ZL_errorCode(r);

  geozl_decoder dec;
  r = decoder_open(&dec, verify, errCtx, errCtxSize);
  if (ZL_isError(r)) {
    geozl_2d_graph_close_c(enc);
    return (int)ZL_errorCode(r);
  }

  // graph_open refused a numElts * eltWidth that overflows.
  const size_t cap = geozl_2d_compress_bound_c(numElts * eltWidth, 0);
  void *cbuf = cap == 0 ? NULL : malloc(cap);
  void *dbuf = NULL;
  double bestEnc = DBL_MAX;
  double bestDec = DBL_MAX;
  double runEnc = 0.0;
  double runDec = 0.0;
  double mark;
  size_t sz = 0;
  size_t dsize;
  int rc = 0;

  if (cbuf == NULL) {
    if (cap == 0)
      geozl_recipe_fail(errCtx, errCtxSize,
                        "a tile of %zu bytes has no frame size bound",
                        numElts * eltWidth);
    else
      geozl_recipe_fail(errCtx, errCtxSize,
                        "out of memory for a %zu-byte frame", cap);
    rc = (int)ZL_ErrorCode_allocation;
    goto done;
  }

  mark = now_sec();
  for (size_t i = 0; i < reps; ++i) {
    double t0 = now_sec();
    r = graph_run(enc, src, numElts, NULL, 0, cbuf, cap, &sz, errCtx,
                  errCtxSize);
    double dt = now_sec() - t0;
    if (ZL_isError(r)) {
      rc = (int)ZL_errorCode(r);
      goto done;
    }
    if (dt < bestEnc)
      bestEnc = dt;
  }
  runEnc = now_sec() - mark;

  rc = geozl_2d_frame_dsize_c(cbuf, sz, &dsize);
  if (rc != 0) {
    geozl_recipe_fail(errCtx, errCtxSize,
                      "the frame just written has no readable size: %s",
                      ZL_ErrorCode_toString((ZL_ErrorCode)rc));
    goto done;
  }
  dbuf = malloc(dsize ? dsize : 1); // malloc is max-aligned, fine for numeric
  if (dbuf == NULL) {
    geozl_recipe_fail(errCtx, errCtxSize,
                      "out of memory for %zu decoded bytes", dsize);
    rc = (int)ZL_ErrorCode_allocation;
    goto done;
  }

  mark = now_sec();
  for (size_t i = 0; i < reps; ++i) {
    double t0 = now_sec();
    r = decoder_run(&dec, cbuf, sz, dbuf, dsize, NULL, errCtx, errCtxSize);
    double dt = now_sec() - t0;
    if (ZL_isError(r)) {
      rc = (int)ZL_errorCode(r);
      goto done;
    }
    if (dt < bestDec)
      bestDec = dt;
  }
  runDec = now_sec() - mark;

  if (compSize != NULL)
    *compSize = sz;
  if (encSec != NULL)
    *encSec = best_or_mean(bestEnc, runEnc, reps);
  if (decSec != NULL)
    *decSec = best_or_mean(bestDec, runDec, reps);

done:
  free(dbuf);
  free(cbuf);
  decoder_close(&dec);
  geozl_2d_graph_close_c(enc);
  return rc;
}

// Resolve a profiler prior into predictors. A named predictor includes ID.
static int resolve_prior(const char *prior, geozl_predictor *out,
                         size_t *outN) {
  if (prior == NULL || prior[0] == '\0') {
    size_t k = 0;
    for (int p = 0; p < GEOZL_PRED_COUNT; ++p)
      out[k++] = (geozl_predictor)p; // includes GEOZL_PRED_ID last
    *outN = k;
    return 0;
  }
  if (strcmp(prior, "none") == 0 || strcmp(prior, "id") == 0) {
    out[0] = GEOZL_PRED_ID;
    *outN = 1;
    return 0;
  }
  // Match pred_name so the spelling has one source.
  for (int p = 0; p < GEOZL_PRED_COUNT; ++p) {
    if (p == GEOZL_PRED_ID)
      continue; // handled above, and it takes no second pass
    if (strcmp(prior, pred_name((geozl_predictor)p)) == 0) {
      out[0] = (geozl_predictor)p;
      out[1] = GEOZL_PRED_ID;
      *outN = 2;
      return 0;
    }
  }
  return -1;
}

GEOZL_API int geozl_2d_grid_c(const char *prior, size_t eltWidth, char *names,
                              size_t stride, size_t maxNames, size_t *outCount) {
  geozl_predictor preds[GEOZL_PRED_COUNT];
  size_t nbPreds = 0;
  if (resolve_prior(prior, preds, &nbPreds) != 0)
    return -1;
  // A shorter slot would cut a name into one that does not parse.
  if (maxNames != 0 && (names == NULL || stride < GEOZL_2D_NAME_MAX))
    return -1;

  size_t k = 0;
  for (size_t i = 0; i < nbPreds; ++i) {
    for (int t = 0; t < GEOZL_TERM_COUNT; ++t) {
      if (((geozl_terminal)t == GEOZL_TERM_T_ENTROPY ||
           (geozl_terminal)t == GEOZL_TERM_T_ZSTD) &&
          (eltWidth < 2 || eltWidth > 8))
        continue;
      // ZL_GRAPH_ENTROPY tops out at 2, and so does categorical's entropy arm
      if (((geozl_terminal)t == GEOZL_TERM_ENTROPY ||
           (geozl_terminal)t == GEOZL_TERM_CATEGORICAL) &&
          eltWidth > 2)
        continue;
      // lanes takes 1, 2, 4 or 8 bytes, the widths its lane header names
      if ((geozl_terminal)t == GEOZL_TERM_LANES && eltWidth != 1 &&
          eltWidth != 2 && eltWidth != 4 && eltWidth != 8)
        continue;
      if (k < maxNames)
        candidate_name(preds[i], (geozl_terminal)t, names + k * stride, stride);
      k++;
    }
  }
  if (outCount != NULL)
    *outCount = k;
  return 0;
}
