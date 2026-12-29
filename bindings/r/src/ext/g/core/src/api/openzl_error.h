#ifndef GEOZL_API_OPENZL_ERROR_H
#define GEOZL_API_OPENZL_ERROR_H

#include "openzl/zl_errors.h"

#include <stddef.h>

// Write an error of OpenZL in one line. ctx is what the getErrorContextString
// of the failed object returns, several lines with a stack trace, or NULL.
void geozl_openzl_error(char *dst, size_t cap, ZL_Report r, const char *ctx);

#endif // GEOZL_API_OPENZL_ERROR_H
