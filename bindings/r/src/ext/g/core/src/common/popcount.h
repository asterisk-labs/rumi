#ifndef GEOZL_GPU_POPCOUNT_H
#define GEOZL_GPU_POPCOUNT_H

#include <stdint.h>

// Base x86-64 has no POPCNT instruction, so the builtin would call libgcc.
// Count the bits inline there instead.
#if (defined(__x86_64__) || defined(__i386__)) && !defined(__POPCNT__)
#define GEOZL_GPU_SOFT_POPCOUNT 1
#endif

static inline unsigned geozl_gpu_popcount64(uint64_t value) {
#if defined(GEOZL_GPU_SOFT_POPCOUNT) ||                                        \
    !(defined(__GNUC__) || defined(__clang__))
  value -= (value >> 1) & 0x5555555555555555u;
  value = (value & 0x3333333333333333u) + ((value >> 2) & 0x3333333333333333u);
  value = (value + (value >> 4)) & 0x0F0F0F0F0F0F0F0Fu;
  return (unsigned)((value * 0x0101010101010101u) >> 56);
#else
  return (unsigned)__builtin_popcountll(value);
#endif
}

#endif // GEOZL_GPU_POPCOUNT_H
