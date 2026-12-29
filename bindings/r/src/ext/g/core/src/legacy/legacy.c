#include "legacy.h"
#include "kernels.h"

#include "geozl/geozl.h"

#include "common/graph_num1to1.h"
#include "common/predictor_binding.h"

// Keep the notice on the decoding thread until its caller reads it.
static _Thread_local int marked;

void geozl_legacy_mark(void) { marked = 1; }

const char *geozl_legacy_notice(void) {
  if (!marked)
    return NULL;
  marked = 0;
  return "GeoZL 1.0 will not read this frame. Compress its tile again.";
}

static ZL_Report decode_planar_zigzag(ZL_Decoder *dictx,
                                      const ZL_Input *ins[]) {
  geozl_legacy_mark();
  return geozl_predictor_decode(dictx, ins, planar_zigzag_decode);
}

static ZL_Report decode_med_zigzag(ZL_Decoder *dictx, const ZL_Input *ins[]) {
  geozl_legacy_mark();
  return geozl_predictor_decode(dictx, ins, med_zigzag_decode);
}

static const ZL_TypedDecoderDesc kLegacy[] = {
    {
        .gd = GEOZL_NUM1TO1_GRAPH(0x72D70F),
        .transform_f = decode_planar_zigzag,
        .name = "geozl.lossless.planar_zigzag",
    },
    {
        .gd = GEOZL_NUM1TO1_GRAPH(0x72D711),
        .transform_f = decode_med_zigzag,
        .name = "geozl.lossless.med_zigzag",
    },
};

ZL_Report geozl_register_legacy(ZL_DCtx *dctx) {
  for (size_t i = 0; i < sizeof(kLegacy) / sizeof(kLegacy[0]); ++i) {
    ZL_Report r = ZL_DCtx_registerTypedDecoder(dctx, &kLegacy[i]);
    if (ZL_isError(r))
      return r;
  }
  return ZL_returnSuccess();
}
