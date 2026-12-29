// The decoder as a node of an OpenZL graph.

#ifndef GEOZL_CODECS_WAVELET_DECODE_BINDING_H
#define GEOZL_CODECS_WAVELET_DECODE_BINDING_H

#include "graph_wavelet.h"
#include "openzl/zl_dtransform.h" // ZL_Decoder, ZL_TypedDecoderDesc

ZL_Report DI_geozl_wavelet(ZL_Decoder *dictx, const ZL_Input *ins[]);

// Its opaque pointer is not an address, it holds a bit for every group to read.
// NULL reads them all.
#define DI_WAVELET(id)                                                         \
  {                                                                            \
    .gd = WAVELET_GRAPH(id), .transform_f = DI_geozl_wavelet,                  \
    .name = "geozl.lossy.wavelet",                                             \
  }

#endif // GEOZL_CODECS_WAVELET_DECODE_BINDING_H
