#ifndef GEOZL_COMMON_FAIL_H
#define GEOZL_COMMON_FAIL_H

#include "printf_attr.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

// Write the reason in err, when there is room for one, and return 1.
GEOZL_PRINTF(3, 4)
static inline int geozl_fail(char *err, size_t errSize, const char *fmt, ...) {
  if (err != NULL && errSize != 0) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errSize, fmt, ap);
    va_end(ap);
  }
  return 1;
}

#endif // GEOZL_COMMON_FAIL_H
