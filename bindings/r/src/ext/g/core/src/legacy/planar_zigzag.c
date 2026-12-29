#include "kernels.h"

#include "codecs/planar/decode_planar_kernel.h"

int planar_zigzag_decode(void *dst, const void *src, size_t width,
                         size_t nbElts, size_t eltWidth) {
  return geozl_unzigzag(dst, src, width, nbElts, eltWidth) ||
         planar_decode(dst, dst, width, nbElts, eltWidth);
}
