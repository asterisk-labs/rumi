#ifndef GEOZL_VERSION_H
#define GEOZL_VERSION_H

#include "geozl/export.h"

#if defined(__cplusplus)
extern "C" {
#endif

// The VERSION this library was built from, such as "0.36.0-beta.1".
GEOZL_API const char *geozl_version(void);

#if defined(__cplusplus)
}
#endif

#endif // GEOZL_VERSION_H
