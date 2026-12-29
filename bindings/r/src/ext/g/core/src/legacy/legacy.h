#ifndef GEOZL_LEGACY_H
#define GEOZL_LEGACY_H

#include "openzl/zl_decompress.h" // ZL_DCtx
#include "openzl/zl_errors.h"     // ZL_Report

// Register the decoders of this folder.
ZL_Report geozl_register_legacy(ZL_DCtx *dctx);

// Leave a notice on this thread for geozl_legacy_notice.
void geozl_legacy_mark(void);

#endif // GEOZL_LEGACY_H
