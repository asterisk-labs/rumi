#ifndef GEOZL_CODECS_LANES_DECODE_KERNEL_H
#define GEOZL_CODECS_LANES_DECODE_KERNEL_H

#include <stddef.h>
#include <stdint.h>

// Join `width` byte lanes into `count` native integers, lane k holding byte k
// from the lowest byte. dst must be aligned to width and must not alias lanes.
// Returns nonzero for null pointers, zero count, or invalid width.
int lanes_join(void *dst, const uint8_t *lanes, size_t count,
               size_t width);

#endif // GEOZL_CODECS_LANES_DECODE_KERNEL_H
