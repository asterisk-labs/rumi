#ifndef GEOZL_API_CHAIN_GRAPH_H
#define GEOZL_API_CHAIN_GRAPH_H

#include "chain.h"
#include "quant.h"

#include "openzl/zl_compressor.h"

// Build the graph of a chain that geozl_2d_chain_check_c accepts, for this
// tile. Returns ZL_GRAPH_ILLEGAL on failure, with a message in err unless
// OpenZL is the one that failed.
ZL_GraphID geozl_chain_graph(ZL_Compressor *c, const geozl_codec *chain,
                             size_t length, const geozl_tile *tile, char *err,
                             size_t errSize);

// Defined in encoder_registry.c, beside the three builders that it calls.
ZL_NodeID geozl_quant_node(ZL_Compressor *c, const geozl_quant_params *params,
                           int dtype);

#endif // GEOZL_API_CHAIN_GRAPH_H
