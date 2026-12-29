#include "geozl/geozl.h"

#include "codecs/average/encode_average_binding.h"
#include "codecs/deinterleave/encode_deinterleave_binding.h"
#include "codecs/delta_n/encode_delta_n_binding.h"
#include "codecs/delta_w/encode_delta_w_binding.h"
#include "codecs/lanes/encode_lanes_binding.h"
#include "codecs/med/encode_med_binding.h"
#include "codecs/nodata/encode_nodata_binding.h"
#include "codecs/pfor/encode_pfor_binding.h"
#include "codecs/planar/encode_planar_binding.h"
#include "codecs/planar_zigzag_lanes/encode_planar_zigzag_lanes_binding.h"
#include "codecs/planar_zigzag_pfor/encode_planar_zigzag_pfor_binding.h"
#include "codecs/quant_linear/encode_quant_linear_binding.h"
#include "codecs/quant_log/encode_quant_log_binding.h"
#include "codecs/quant_sqrt/encode_quant_sqrt_binding.h"
#include "codecs/wavelet/encode_wavelet_binding.h"
#include "codecs/wp_static/encode_wp_static_binding.h"

#include "chain_graph.h"                            // geozl_quant_node
#include "codecs/quant_linear/quant_linear_check.h" // quant_linear_params_ok
#include "codecs/quant_log/graph_quant_log.h"       // QUANT_LOG_PARAM_*
#include "codecs/quant_log/quant_log_check.h"       // quant_log_params_ok
#include "codecs/quant_sqrt/graph_quant_sqrt.h"     // QUANT_SQRT_PARAM_*
#include "codecs/quant_sqrt/quant_sqrt_check.h"     // quant_sqrt_params_ok
#include "codecs/wavelet/graph_wavelet.h"           // WAVELET_PARAM_*
#include "codecs/wavelet/groups.h"                  // wavelet_groups_refused
#include "codecs/wavelet/layout.h"                  // WAVELET_MAX_EXTENT
#include "common/endian.h"                          // geozl_st_le64
#include "common/fail.h"                            // geozl_fail
#include "common/graph_num1to1.h"                   // GEOZL_PARAM_WIDTH

#include "openzl/zl_compressor.h"
#include "openzl/zl_ctransform.h"
#include "openzl/zl_localParams.h"

#include <string.h>

// OpenZL dereferences the compressor, so a NULL one is refused here.
static ZL_NodeID register_encoder(ZL_Compressor *c,
                                  const ZL_TypedEncoderDesc *desc) {
  return c == NULL ? ZL_NODE_ILLEGAL
                   : ZL_Compressor_registerTypedEncoder(c, desc);
}

// Register a predictor and attach the geometry it reads.
static ZL_NodeID geometry_node(ZL_Compressor *c,
                               const ZL_TypedEncoderDesc *desc, uint32_t width,
                               uint32_t planes) {
  ZL_NodeID base = register_encoder(c, desc);
  if (!ZL_NodeID_isValid(base))
    return base;
  const ZL_IntParam ip[2] = {
      {.paramId = GEOZL_PARAM_WIDTH, .paramValue = (int)width},
      {.paramId = GEOZL_PARAM_PLANES, .paramValue = (int)planes},
  };
  // one plane is what the codec assumes, so leave the param off
  ZL_LocalParams lp = {.intParams = {.intParams = ip,
                                     .nbIntParams = planes > 1 ? 2u : 1u}};
  ZL_NodeParameters np = {.localParams = &lp};
  ZL_RESULT_OF(ZL_NodeID) r = ZL_Compressor_parameterizeNode(c, base, &np);
  return ZL_RES_isError(r) ? ZL_NODE_ILLEGAL : ZL_RES_value(r);
}

// delta_w only reads to its left, so it never crosses a plane boundary.
static ZL_NodeID width_node(ZL_Compressor *c, const ZL_TypedEncoderDesc *desc,
                            uint32_t width) {
  return geometry_node(c, desc, width, 1);
}

ZL_NodeID geozl_node_delta_w(ZL_Compressor *c, uint32_t width) {
  const ZL_TypedEncoderDesc desc = EI_DELTA_W(GEOZL_CTID_DELTA_W);
  return width_node(c, &desc, width);
}
ZL_NodeID geozl_node_delta_n(ZL_Compressor *c, uint32_t width,
                            uint32_t planes) {
  const ZL_TypedEncoderDesc desc = EI_DELTA_N(GEOZL_CTID_DELTA_N);
  return geometry_node(c, &desc, width, planes);
}
ZL_NodeID geozl_node_planar(ZL_Compressor *c, uint32_t width,
                            uint32_t planes) {
  const ZL_TypedEncoderDesc desc = EI_PLANAR(GEOZL_CTID_PLANAR);
  return geometry_node(c, &desc, width, planes);
}
ZL_NodeID geozl_node_planar_zigzag_pfor(ZL_Compressor *c, uint32_t width,
                                        uint32_t planes) {
  const ZL_TypedEncoderDesc desc =
      EI_PLANAR_ZIGZAG_PFOR(GEOZL_CTID_PLANAR_ZIGZAG_PFOR);
  return geometry_node(c, &desc, width, planes);
}
ZL_NodeID geozl_node_planar_zigzag_lanes(ZL_Compressor *c,
                                         uint32_t width,
                                         uint32_t planes) {
  const ZL_TypedEncoderDesc desc =
      EI_PLANAR_ZIGZAG_LANES(GEOZL_CTID_PLANAR_ZIGZAG_LANES);
  return geometry_node(c, &desc, width, planes);
}

ZL_NodeID geozl_node_lanes(ZL_Compressor *c) {
  const ZL_TypedEncoderDesc desc = EI_LANES(GEOZL_CTID_LANES);
  return register_encoder(c, &desc);
}
ZL_NodeID geozl_node_med(ZL_Compressor *c, uint32_t width,
                            uint32_t planes) {
  const ZL_TypedEncoderDesc desc = EI_MED(GEOZL_CTID_MED);
  return geometry_node(c, &desc, width, planes);
}
ZL_NodeID geozl_node_average(ZL_Compressor *c, uint32_t width,
                            uint32_t planes) {
  const ZL_TypedEncoderDesc desc = EI_AVERAGE(GEOZL_CTID_AVERAGE);
  return geometry_node(c, &desc, width, planes);
}
ZL_NodeID geozl_node_wp_static(ZL_Compressor *c, uint32_t width,
                            uint32_t planes) {
  const ZL_TypedEncoderDesc desc = EI_WP_STATIC(GEOZL_CTID_WP_STATIC);
  return geometry_node(c, &desc, width, planes);
}

ZL_NodeID geozl_node_deinterleave(ZL_Compressor *c) {
  const ZL_TypedEncoderDesc desc = EI_DEINTERLEAVE(GEOZL_CTID_DEINTERLEAVE);
  return register_encoder(c, &desc);
}

ZL_NodeID geozl_node_pfor(ZL_Compressor *c) {
  const ZL_TypedEncoderDesc desc = EI_PFOR(GEOZL_CTID_PFOR);
  return register_encoder(c, &desc);
}

ZL_NodeID geozl_node_nodata(ZL_Compressor *c, uint32_t width,
                            geozl_nodata_mode mode, uint64_t valueBits,
                            int dtype, double radius) {
  // Sentinel mode needs the dtype to order samples around the sentinel.
  const int guard =
      mode == GEOZL_NODATA_VALUE || mode == GEOZL_NODATA_VALUE_LOWEST;
  if (mode != GEOZL_NODATA_NAN && !guard)
    return ZL_NODE_ILLEGAL;
  if (guard && !GEOZL_DT_OK(dtype))
    return ZL_NODE_ILLEGAL;
  const ZL_TypedEncoderDesc desc = EI_NODATA(GEOZL_CTID_NODATA);
  ZL_NodeID base = register_encoder(c, &desc);
  if (!ZL_NodeID_isValid(base))
    return base;
  // The pattern is 8 bytes whatever the sample width, a copy param rather than
  // an int param because an int cannot carry a 64-bit double's bits.
  uint8_t bits[8];
  geozl_st_le64(bits, valueBits);
  const ZL_IntParam ip[3] = {
      {.paramId = GEOZL_NODATA_PARAM_WIDTH, .paramValue = (int)width},
      {.paramId = GEOZL_NODATA_PARAM_MODE, .paramValue = (int)mode},
      {.paramId = GEOZL_NODATA_PARAM_DTYPE, .paramValue = dtype},
  };
  uint8_t rad[8];
  geozl_st_le_f64(rad, radius);
  const ZL_CopyParam cp[2] = {
      {.paramId = GEOZL_NODATA_PARAM_VALUE,
       .paramPtr = bits,
       .paramSize = sizeof(bits)},
      {.paramId = GEOZL_NODATA_PARAM_RADIUS,
       .paramPtr = rad,
       .paramSize = sizeof(rad)},
  };
  ZL_LocalParams lp = {
      .intParams = {.intParams = ip, .nbIntParams = guard ? 3u : 2u},
      .copyParams = {.copyParams = cp, .nbCopyParams = 2},
  };
  ZL_NodeParameters np = {.localParams = &lp};
  ZL_RESULT_OF(ZL_NodeID) r = ZL_Compressor_parameterizeNode(c, base, &np);
  return ZL_RES_isError(r) ? ZL_NODE_ILLEGAL : ZL_RES_value(r);
}

// The quantizers refuse what their kernels would, so bad input fails here and
// not as a GENERIC error once compression runs.
ZL_NodeID geozl_node_quant_linear(ZL_Compressor *c,
                                  const quant_linear_params *params,
                                  int dtype) {
  if (c == NULL || !quant_linear_params_ok(params, dtype))
    return ZL_NODE_ILLEGAL;
  const ZL_TypedEncoderDesc desc = EI_QUANT_LINEAR(GEOZL_CTID_QUANT_LINEAR);
  ZL_NodeID base = register_encoder(c, &desc);
  if (!ZL_NodeID_isValid(base))
    return base;
  const ZL_IntParam ip = {.paramId = QUANT_LINEAR_PARAM_DTYPE,
                          .paramValue = dtype};
  const ZL_CopyParam cp = {.paramId = QUANT_LINEAR_PARAM_PARAMS,
                           .paramPtr = params,
                           .paramSize = sizeof(*params)};
  ZL_LocalParams lp = {
      .intParams = {.intParams = &ip, .nbIntParams = 1},
      .copyParams = {.copyParams = &cp, .nbCopyParams = 1},
  };
  ZL_NodeParameters np = {.localParams = &lp};
  ZL_RESULT_OF(ZL_NodeID) r = ZL_Compressor_parameterizeNode(c, base, &np);
  return ZL_RES_isError(r) ? ZL_NODE_ILLEGAL : ZL_RES_value(r);
}

ZL_NodeID geozl_node_quant_log(ZL_Compressor *c, const quant_log_params *params,
                               int dtype) {
  if (c == NULL || !quant_log_params_ok(params, dtype))
    return ZL_NODE_ILLEGAL;
  const ZL_TypedEncoderDesc desc = EI_QUANT_LOG(GEOZL_CTID_QUANT_LOG);
  ZL_NodeID base = register_encoder(c, &desc);
  if (!ZL_NodeID_isValid(base))
    return base;
  const ZL_IntParam ip = {.paramId = QUANT_LOG_PARAM_DTYPE,
                          .paramValue = dtype};
  const ZL_CopyParam cp = {.paramId = QUANT_LOG_PARAM_PARAMS,
                           .paramPtr = params,
                           .paramSize = sizeof(*params)};
  ZL_LocalParams lp = {
      .intParams = {.intParams = &ip, .nbIntParams = 1},
      .copyParams = {.copyParams = &cp, .nbCopyParams = 1},
  };
  ZL_NodeParameters np = {.localParams = &lp};
  ZL_RESULT_OF(ZL_NodeID) r = ZL_Compressor_parameterizeNode(c, base, &np);
  return ZL_RES_isError(r) ? ZL_NODE_ILLEGAL : ZL_RES_value(r);
}

ZL_NodeID geozl_node_quant_sqrt(ZL_Compressor *c,
                                const quant_sqrt_params *params, int dtype) {
  if (c == NULL || !quant_sqrt_params_ok(params, dtype))
    return ZL_NODE_ILLEGAL;
  const ZL_TypedEncoderDesc desc = EI_QUANT_SQRT(GEOZL_CTID_QUANT_SQRT);
  ZL_NodeID base = register_encoder(c, &desc);
  if (!ZL_NodeID_isValid(base))
    return base;
  const ZL_IntParam ip = {.paramId = QUANT_SQRT_PARAM_DTYPE,
                          .paramValue = dtype};
  const ZL_CopyParam cp = {.paramId = QUANT_SQRT_PARAM_PARAMS,
                           .paramPtr = params,
                           .paramSize = sizeof(*params)};
  ZL_LocalParams lp = {
      .intParams = {.intParams = &ip, .nbIntParams = 1},
      .copyParams = {.copyParams = &cp, .nbCopyParams = 1},
  };
  ZL_NodeParameters np = {.localParams = &lp};
  ZL_RESULT_OF(ZL_NodeID) r = ZL_Compressor_parameterizeNode(c, base, &np);
  return ZL_RES_isError(r) ? ZL_NODE_ILLEGAL : ZL_RES_value(r);
}

ZL_NodeID geozl_node_wavelet(ZL_Compressor *c, uint32_t width, uint32_t planes,
                             const wavelet_group *groups, size_t numGroups,
                             int dtype, uint64_t nodataBits) {
  if (c == NULL || width == 0 || width > WAVELET_MAX_EXTENT ||
      (dtype != GEOZL_DT_U16 && dtype != GEOZL_DT_I16) ||
      wavelet_groups_refused(groups, numGroups, planes, NULL, 0))
    return ZL_NODE_ILLEGAL;
  const ZL_TypedEncoderDesc desc = EI_WAVELET(GEOZL_CTID_WAVELET);
  ZL_NodeID base = register_encoder(c, &desc);
  if (!ZL_NodeID_isValid(base))
    return base;
  const ZL_IntParam ip[4] = {
      {.paramId = GEOZL_PARAM_WIDTH, .paramValue = (int)width},
      {.paramId = GEOZL_PARAM_PLANES, .paramValue = (int)planes},
      {.paramId = WAVELET_PARAM_DTYPE, .paramValue = dtype},
      {.paramId = WAVELET_PARAM_NODATA, .paramValue = (uint16_t)nodataBits},
  };
  const ZL_CopyParam cp = {.paramId = WAVELET_PARAM_GROUPS,
                           .paramPtr = groups,
                           .paramSize = numGroups * sizeof(*groups)};
  ZL_LocalParams lp = {
      .intParams = {.intParams = ip, .nbIntParams = 4},
      .copyParams = {.copyParams = &cp, .nbCopyParams = 1},
  };
  ZL_NodeParameters np = {.localParams = &lp};
  ZL_RESULT_OF(ZL_NodeID) r = ZL_Compressor_parameterizeNode(c, base, &np);
  return ZL_RES_isError(r) ? ZL_NODE_ILLEGAL : ZL_RES_value(r);
}

ZL_NodeID geozl_quant_node(ZL_Compressor *c, const geozl_quant_params *params,
                           int dtype) {
  switch (params->kind) {
  case GEOZL_CODEC_QUANT_LINEAR:
    return geozl_node_quant_linear(c, &params->as.linear, dtype);
  case GEOZL_CODEC_QUANT_LOG:
    return geozl_node_quant_log(c, &params->as.log, dtype);
  default:
    return geozl_node_quant_sqrt(c, &params->as.sqrt, dtype);
  }
}

// The same scan, fit and grid as geozl_2d_compress_c, so a quantizer gives the
// node that a chain would put in front of its predictor.
ZL_NodeID geozl_node_quant(ZL_Compressor *c, const geozl_codec *quant,
                           uint32_t width, int dtype, int nodataMode,
                           uint64_t nodataBits, const void *src, size_t numElts,
                           char *errCtx, size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (c == NULL || quant == NULL || (src == NULL && numElts != 0)) {
    geozl_fail(errCtx, errCtxSize, "no compressor, quantizer or samples");
    return ZL_NODE_ILLEGAL;
  }
  if (!geozl_codec_is_quant(quant->kind)) {
    geozl_fail(errCtx, errCtxSize, "codec %d is not a quantizer", quant->kind);
    return ZL_NODE_ILLEGAL;
  }
  if (!GEOZL_DT_OK(dtype)) {
    geozl_fail(errCtx, errCtxSize,
               "dtype %d is outside the geozl_dtype codes, which run 0 to %d",
               dtype, (int)GEOZL_DT_F64);
    return ZL_NODE_ILLEGAL;
  }
  if (nodataMode != GEOZL_NODATA_NONE && nodataMode != GEOZL_NODATA_NAN &&
      nodataMode != GEOZL_NODATA_VALUE) {
    geozl_fail(errCtx, errCtxSize, "unknown nodata mode");
    return ZL_NODE_ILLEGAL;
  }
  const geozl_samples in = {.src = src,
                            .numElts = numElts,
                            .dtype = dtype,
                            .skipValue = nodataMode == GEOZL_NODATA_VALUE,
                            .value = nodataBits};
  geozl_codec fitted = *quant;
  geozl_range range;
  geozl_quant_params params;
  if (geozl_quant_refused(quant, errCtx, errCtxSize) != 0 ||
      geozl_quant_scan(&in, &range, errCtx, errCtxSize) != 0 ||
      geozl_quant_fit(&fitted, &in, &range, width, errCtx, errCtxSize) != 0 ||
      geozl_quant_resolve(&fitted, dtype, &range, &params, errCtx,
                          errCtxSize) != 0)
    return ZL_NODE_ILLEGAL;
  const ZL_NodeID node = geozl_quant_node(c, &params, dtype);
  if (!ZL_NodeID_isValid(node))
    geozl_fail(errCtx, errCtxSize, "the compressor refused the quantizer node");
  return node;
}
