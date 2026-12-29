#ifndef GEOZL_LEGACY_KERNELS_H
#define GEOZL_LEGACY_KERNELS_H

#include "common/raster.h"

#include <stddef.h>
#include <stdint.h>

// Undo Zigzag and then the predictor in the name, on one plane. dst may equal
// src. Nonzero for a geometry that planar_decode and med_decode refuse, and dst
// is then left untouched.
int planar_zigzag_decode(void *dst, const void *src, size_t width,
                         size_t nbElts, size_t eltWidth);
int med_zigzag_decode(void *dst, const void *src, size_t width, size_t nbElts,
                      size_t eltWidth);

#define GEOZL_UNZIGZAG(T, B)                                                   \
  do {                                                                         \
    T *d = (T *)dst;                                                           \
    const T *s = (const T *)src;                                               \
    for (size_t i = 0; i < nbElts; ++i)                                        \
      d[i] = (T)((T)(s[i] >> 1) ^ (T)(0 - (T)(s[i] & 1)));                     \
  } while (0)

static inline int geozl_unzigzag(void *dst, const void *src, size_t width,
                                 size_t nbElts, size_t eltWidth) {
  GEOZL_ROW_DISPATCH(w, GEOZL_UNZIGZAG);
}

#undef GEOZL_UNZIGZAG

#endif // GEOZL_LEGACY_KERNELS_H
