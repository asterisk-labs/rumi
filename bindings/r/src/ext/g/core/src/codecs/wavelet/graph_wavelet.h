// The graph definition that the encoder and the decoder of the codec share. A
// stream of numbers comes in and bytes come out. They are already compressed,
// so nothing should follow but a store.

#ifndef GEOZL_CODECS_WAVELET_GRAPH_H
#define GEOZL_CODECS_WAVELET_GRAPH_H

#include "common/graph_num1to1.h" // GEOZL_PARAM_WIDTH, GEOZL_PARAM_PLANES

#include "openzl/zl_data.h" // ZL_Type_*, ZL_STREAMTYPELIST

// The parameter with the groups, an array of wavelet_group. The width and the
// planes come beside it, as in every node that predicts, and then the type of
// the samples and the bits of one without data.
#define WAVELET_PARAM_GROUPS 1
#define WAVELET_PARAM_DTYPE 3
#define WAVELET_PARAM_NODATA 4

#define WAVELET_GRAPH(id)                                                      \
  {                                                                            \
    .CTid = (id), .inStreamType = ZL_Type_numeric,                             \
    .outStreamTypes = ZL_STREAMTYPELIST(ZL_Type_serial)                        \
  }

#endif // GEOZL_CODECS_WAVELET_GRAPH_H
