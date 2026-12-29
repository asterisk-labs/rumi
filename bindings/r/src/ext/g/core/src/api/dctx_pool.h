#ifndef GEOZL_2D_DCTX_POOL_H
#define GEOZL_2D_DCTX_POOL_H

#include "openzl/zl_decompress.h" // ZL_DCtx

#include <stddef.h>

// Reuse contexts across calls. Both functions are thread safe.

// Take a registered context, or NULL when none is free.
ZL_DCtx *geozl_dctx_take(void);

// Give back only after a successful read. Retain it when space allows, or
// free it. decodedSize is the decoded tile's byte count.
void geozl_dctx_give(ZL_DCtx *dctx, size_t decodedSize);

#endif // GEOZL_2D_DCTX_POOL_H
