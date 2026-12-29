// The encoder of a tensor, without OpenZL.

#ifndef GEOZL_WAVELET_ENCODE_KERNEL_H
#define GEOZL_WAVELET_ENCODE_KERNEL_H

#include "codecs/wavelet/layout.h"

// Room for the payload of any tensor of this shape, 0 for one that the codec
// does not take
size_t wavelet_encode_bound(size_t planes, size_t rows, size_t cols);

// Codes a tensor of planes x rows x cols values of dtype, uint16 or int16. One
// with the bits nodata has no data, and none can be under it. dst has
// wavelet_encode_bound bytes and header WAVELET_HEADER_MAX, and the two sizes
// are what was written. Returns 0 or a WV_ status, WV_ARGUMENT for groups,
// shapes or values that the codec does not take.
int wavelet_encode(uint8_t *dst, size_t *size, uint8_t *header,
                   size_t *headerSize, const uint16_t *src, size_t planes,
                   size_t rows, size_t cols, int dtype, uint16_t nodata,
                   const wavelet_group *groups, size_t numGroups);

#endif // GEOZL_WAVELET_ENCODE_KERNEL_H
