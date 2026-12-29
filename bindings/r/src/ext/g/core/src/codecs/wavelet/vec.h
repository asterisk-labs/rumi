// The vectors of the wavelet codec. A kernel is written once with the names of
// this file, and vec_each.h compiles it for SSE2, AVX2 and NEON.
//
//   V   a block of 256 bits, one register with AVX2 and two with the others
//   H   half a block
//
// A name says what it does and to which numbers. v_add16(a, b) adds 16 bit
// numbers and v_min_u16 takes the smaller ones without a sign. It stands for
// v_add16_sse2, v_add16_avx2 or v_add16_neon, as ISA says. Their code is in
// vec_x86.h and vec_neon.h, in the order of the list at the end of this file.

#ifndef GEOZL_WAVELET_VEC_H
#define GEOZL_WAVELET_VEC_H

#include "common/simd.h"

// The vectors need GCC or Clang and 64 bits, all the others run the plain code
#if GEOZL_SIMD_X86 && GEOZL_SIMD_DISPATCH && defined(__x86_64__)
#define VEC_X86 1
#else
#define VEC_X86 0
#endif
#if GEOZL_SIMD_HAS_NEON && defined(__aarch64__) &&                             \
    (defined(__GNUC__) || defined(__clang__))
#define VEC_NEON 1
#else
#define VEC_NEON 0
#endif

#include <string.h>

#define VEC_NAME_(name, isa) name##_##isa
#define VEC_NAME(name, isa) VEC_NAME_(name, isa)
#define X(name) VEC_NAME(name, ISA) // name of something of this set

#define VEC_INLINE static inline __attribute__((always_inline))
#define KERNEL X(ISA_TARGET) static     // goes in the table of a file
#define HELPER X(ISA_TARGET) VEC_INLINE // what a kernel calls
#define ISA_TARGET_sse2
#define ISA_TARGET_avx2 GEOZL_TARGET_AVX2
#define ISA_TARGET_neon

// SSE2 cannot look up bytes in a table nor multiply to 64 bits with a sign
#define HAS_ALL X(ISA_ALL)
#define ISA_ALL_sse2 0
#define ISA_ALL_avx2 1
#define ISA_ALL_neon 1

// name() gives the table of this machine, table_sse2 or another, or plain
#if VEC_X86
#define VEC_CASES(table)                                                       \
  case GEOZL_SIMD_SSE2:                                                        \
    return &table##_sse2;                                                      \
  case GEOZL_SIMD_AVX2:                                                        \
    return &table##_avx2;
#elif VEC_NEON
#define VEC_CASES(table)                                                       \
  case GEOZL_SIMD_NEON:                                                        \
    return &table##_neon;
#else
#define VEC_CASES(table)
#endif
#define VEC_PICK(name, type, table, plain)                                     \
  static const type *name(void) {                                              \
    switch (geozl_simd_now()) {                                                \
      VEC_CASES(table)                                                         \
    default:                                                                   \
      return &plain;                                                           \
    }                                                                          \
  }

// What is one instruction in every set, as x86 calls it without its prefix and
// as NEON does, with the type of NEON
// clang-format off
#define VEC_SIMPLE(OP)                                                         \
  OP(v_add8,        add_epi8,        vaddq_u8,       uint8x16_t)               \
  OP(v_sat_add_u8,  adds_epu8,       vqaddq_u8,      uint8x16_t)               \
  OP(v_sat_sub_u8,  subs_epu8,       vqsubq_u8,      uint8x16_t)               \
  OP(v_min_u8,      min_epu8,        vminq_u8,       uint8x16_t)               \
  OP(v_eq8,         cmpeq_epi8,      vceqq_u8,       uint8x16_t)               \
  OP(v_zip_lo8,     unpacklo_epi8,   vzip1q_u8,      uint8x16_t)               \
  OP(v_zip_hi8,     unpackhi_epi8,   vzip2q_u8,      uint8x16_t)               \
  OP(v_add16,       add_epi16,       vaddq_u16,      uint16x8_t)               \
  OP(v_sub16,       sub_epi16,       vsubq_u16,      uint16x8_t)               \
  OP(v_add32,       add_epi32,       vaddq_u32,      uint32x4_t)               \
  OP(v_sub32,       sub_epi32,       vsubq_u32,      uint32x4_t)               \
  OP(v_add64,       add_epi64,       vaddq_u64,      uint64x2_t)               \
  OP(v_sub64,       sub_epi64,       vsubq_u64,      uint64x2_t)               \
  OP(v_sat_add_s16, adds_epi16,      vqaddq_s16,     int16x8_t)                \
  OP(v_sat_add_u16, adds_epu16,      vqaddq_u16,     uint16x8_t)               \
  OP(v_sat_sub_u16, subs_epu16,      vqsubq_u16,     uint16x8_t)               \
  OP(v_avg_u16,     avg_epu16,       vrhaddq_u16,    uint16x8_t)               \
  OP(v_mul16,       mullo_epi16,     vmulq_u16,      uint16x8_t)               \
  OP(v_mulh_u16,    mulhi_epu16,     neon_mulh_u16,  uint16x8_t)               \
  OP(v_eq16,        cmpeq_epi16,     vceqq_u16,      uint16x8_t)               \
  OP(v_gt8,         cmpgt_epi8,      vcgtq_s8,       int8x16_t)                \
  OP(v_gt16,        cmpgt_epi16,     vcgtq_s16,      int16x8_t)                \
  OP(v_min_s16,     min_epi16,       vminq_s16,      int16x8_t)                \
  OP(v_max_s16,     max_epi16,       vmaxq_s16,      int16x8_t)                \
  OP(v_zip_lo16,    unpacklo_epi16,  vzip1q_u16,     uint16x8_t)               \
  OP(v_zip_hi16,    unpackhi_epi16,  vzip2q_u16,     uint16x8_t)               \
  OP(v_zip_lo32,    unpacklo_epi32,  vzip1q_u32,     uint32x4_t)               \
  OP(v_zip_hi32,    unpackhi_epi32,  vzip2q_u32,     uint32x4_t)
// clang-format on

#if VEC_X86
#include "vec_x86.h"
#elif VEC_NEON
#include "vec_neon.h"
#endif

// Whole blocks. A V has 32 numbers of 8 bits, 16 of 16 bits or 8 of 32 bits,
// and an H has half of that.
#define V X(V)
#define v_load X(v_load)
#define v_store X(v_store)
#define v_hold X(v_hold) // keeps a load in its register
#define v_zero X(v_zero)
#define v_set8 X(v_set8)
#define v_set16 X(v_set16)
#define v_set32 X(v_set32) // the same number everywhere
#define v_low X(v_low)     // the first half
#define v_high X(v_high)   // the second
#define v_join X(v_join)
#define v_lows X(v_lows) // the first halves of two blocks
#define v_highs X(v_highs)

// Bits
#define v_and X(v_and)
#define v_or X(v_or)
#define v_xor X(v_xor)
#define v_andnot X(v_andnot) // the bits of b that a does not have
#define v_select X(v_select) // b where the mask m is set, else a
#define v_any X(v_any)       // whether a bit is set

// Arithmetic, sat stops at the limits of the type
#define v_add8 X(v_add8)
#define v_add16 X(v_add16)
#define v_add32 X(v_add32)
#define v_add64 X(v_add64)
#define v_sat_add_u8 X(v_sat_add_u8)
#define v_sat_add_s16 X(v_sat_add_s16)
#define v_sat_add_u16 X(v_sat_add_u16)
#define v_sub16 X(v_sub16)
#define v_sub32 X(v_sub32)
#define v_sub64 X(v_sub64)
#define v_sat_sub_u8 X(v_sat_sub_u8)
#define v_sat_sub_u16 X(v_sat_sub_u16)
#define v_avg_u16 X(v_avg_u16) // rounds up
#define v_mul16 X(v_mul16)     // the low half of a product
#define v_mul32 X(v_mul32)
#define v_mulh_u16 X(v_mulh_u16) // the high half
#define v_mulr16 X(v_mulr16)     // a b / 2^15 rounded, of 16 bits
#define v_mulr15 X(v_mulr15)     // the same for 32 bits and half a block of 16
#define v_mul_wide X(v_mul_wide) // 16 columns times one number, to 32 bits
#define v_abs8 X(v_abs8)
#define v_abs16 X(v_abs16)
#define v_abs32 X(v_abs32)
#define v_sign8 X(v_sign8) // a with the sign of s, 0 where s is 0

// Shifts by any count. sar repeats the sign.
#define v_shl16 X(v_shl16)
#define v_shr16 X(v_shr16)
#define v_sar16 X(v_sar16)
#define v_shl32 X(v_shl32)
#define v_shr32 X(v_shr32)
#define v_sar32 X(v_sar32)

// Comparisons. eq and gt give a mask of ones. most and least take all the
// numbers of a block.
#define v_eq8 X(v_eq8)
#define v_eq16 X(v_eq16)
#define v_gt8 X(v_gt8)
#define v_gt16 X(v_gt16)
#define v_min_u8 X(v_min_u8)
#define v_max_s8 X(v_max_s8)
#define v_min_s16 X(v_min_s16)
#define v_max_s16 X(v_max_s16)
#define v_min_u16 X(v_min_u16)
#define v_max_u16 X(v_max_u16)
#define v_min_s32 X(v_min_s32)
#define v_max_s32 X(v_max_s32)
#define v_min_u32 X(v_min_u32)
#define v_max_u32 X(v_max_u32)
#define v_least_s32 X(v_least_s32)
#define v_most_s32 X(v_most_s32)
#define v_most_u32 X(v_most_u32)
#define v_most16 X(v_most16) // of numbers under 2^15
#define v_mask16 X(v_mask16) // a bit for every column of a mask

// Other sizes. pack stops at the limits of the smaller type.
#define v_wide_s8 X(v_wide_s8) // half a block to the next size
#define v_wide_u8 X(v_wide_u8)
#define v_wide_s16 X(v_wide_s16)
#define v_wide_u16 X(v_wide_u16)
#define v_pack_s32 X(v_pack_s32) // two blocks to 16 bits
#define v_pack_u32 X(v_pack_u32)
#define v_low16 X(v_low16)       // only their low halves
#define v_pack_s16 X(v_pack_s16) // two blocks to 8 bits
#define h_pack_s16 X(h_pack_s16) // one block to 8 bits
#define h_pack_u16 X(h_pack_u16)

// Sums of products. A duo has two numbers of 16 bits for each of 8 columns, or
// the two weights that they are multiplied with. Two rows of 16 bits make two
// duos, whose columns come in an order of their own. The names with undo take
// that back.
#define v_duo32 X(v_duo32)     // 16 bits of a and of b, from bit at on
#define v_duo_of X(v_duo_of)   // two halves of 32 bits
#define v_duo_set X(v_duo_set) // the same two weights for every column
#define v_madd X(v_madd)       // sum + a wa + b wb
#define v_duo16 X(v_duo16)     // of two rows
#define v_undo X(v_undo)
#define v_undo_pack X(v_undo_pack)
#define v_undo_sums X(v_undo_sums) // of every 8 columns
#define v_undo_wide X(v_undo_wide) // 16 bits with their sign, to that order

// Logarithms. An octave is the exponent of a number as a float and two bits of
// its mantissa, so it grows by 4 when the number doubles.
#define v_octave X(v_octave)
#define v_octave16 X(v_octave16) // of numbers of 16 bits under 2^15

// Tables
#define V_columns X(V_columns) // an entry of a table of 8 for each of 8 columns
#define v_columns X(v_columns)
#define v_pick32 X(v_pick32)
#define v_fetch4 X(v_fetch4) // 16 entries of four numbers of 16 bits
#define h_look16 X(h_look16) // 8 numbers of 16 bits, at says which bytes

// For turning a square. The zips work in both halves of a block apart.
#define v_zip_lo8 X(v_zip_lo8)
#define v_zip_hi8 X(v_zip_hi8)
#define v_zip_lo16 X(v_zip_lo16)
#define v_zip_hi16 X(v_zip_hi16)
#define v_zip_lo32 X(v_zip_lo32)
#define v_zip_hi32 X(v_zip_hi32)
#define v_zip_lo64 X(v_zip_lo64)
#define v_zip_hi64 X(v_zip_hi64)

// What follows is only there where HAS_ALL is 1, so SSE2 does not have it.

// Bytes of a table at the places in at, 0 for places from 128 on. The larger
// tables take only places that they have.
#define h_look X(h_look) // in a table of 16
#define h_look32 X(h_look32)
#define h_look64 X(h_look64)
#define v_look X(v_look)     // in one of 64 or 256
#define v_look32 X(v_look32) // a half from each of two tables
#define v_look16 X(v_look16) // every half in its own 16 bytes

#define v_unzip8 X(v_unzip8) // two masks of zipped bytes back to one
#define v_swap32 X(v_swap32) // neighbours change places
#define v_swap64 X(v_swap64)
#define v_split8 X(v_split8) // the even bytes, then the odd ones
#define v_split16 X(v_split16)
#define v_low32 X(v_low32) // every other number of two blocks

#define v_half X(v_half)           // a block where only the first half counts
#define v_least_u16 X(v_least_u16) // the least number of a half, 16 times
#define v_octave8 X(v_octave8)     // octaves of 32 numbers from 32 on, less 512
#define v_madd8 X(v_madd8) // 32 columns of bytes to 16 bits, weights up to 127
#define v_madd64 X(v_madd64)   // sums of 64 bits of 8 columns
#define v_round64 X(v_round64) // which go back to 32 bits, n bits down

#endif // GEOZL_WAVELET_VEC_H
