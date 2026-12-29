#include "kernels.h"

#include "codecs/med/decode_med_kernel.h"

int med_zigzag_decode(void *dst, const void *src, size_t width, size_t nbElts,
                      size_t eltWidth) {
  return geozl_unzigzag(dst, src, width, nbElts, eltWidth) ||
         med_decode(dst, dst, width, nbElts, eltWidth);
}
