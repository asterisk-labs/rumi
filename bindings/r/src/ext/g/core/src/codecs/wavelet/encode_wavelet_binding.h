#ifndef GEOZL_CODECS_WAVELET_ENCODE_BINDING_H
#define GEOZL_CODECS_WAVELET_ENCODE_BINDING_H

#include "graph_wavelet.h"
#include "openzl/zl_ctransform.h" // ZL_Encoder, ZL_TypedEncoderDesc

ZL_Report EI_geozl_wavelet(ZL_Encoder *eictx, const ZL_Input *in);

#define EI_WAVELET(id)                                                         \
  {                                                                            \
    .gd = WAVELET_GRAPH(id), .transform_f = EI_geozl_wavelet,                  \
    .name = "geozl.lossy.wavelet",                                             \
  }

#endif // GEOZL_CODECS_WAVELET_ENCODE_BINDING_H
