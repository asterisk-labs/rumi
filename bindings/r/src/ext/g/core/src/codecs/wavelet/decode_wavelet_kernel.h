// The decoder without OpenZL, which the binding and the C test call. README.md
// has the way of a tile and spec.md the bytes.

#ifndef GEOZL_WAVELET_DECODE_KERNEL_H
#define GEOZL_WAVELET_DECODE_KERNEL_H

#include "codecs/wavelet/layout.h"

// Both functions take the codec header and the payload of a frame, src. They
// return 0, or 1 when something is damaged. No bytes make them read or write
// outside their memory.

// Checks the header, and that the tiles fill the payload. It needs no memory,
// so a caller learns with it how much to take. shape gets the planes, rows and
// columns of the tensor, and scratch the bytes that wavelet_decode works with.
int wavelet_open(size_t shape[3], size_t *scratch, const uint8_t *header,
                 size_t headerSize, const uint8_t *src, size_t size);

// Writes the values of the tensor, plane after plane, to dst. want has a bit
// for every group to read, group 0 the lowest. The planes of the others get the
// sample without data of the header, and the groups that predict a wanted one
// are read on the way.
// scratch may have any alignment.
int wavelet_decode(uint16_t *dst, const uint8_t *header, size_t headerSize,
                   const uint8_t *src, size_t size, unsigned want,
                   void *scratch);

#endif // GEOZL_WAVELET_DECODE_KERNEL_H
