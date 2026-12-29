// The names of vec.h for SSE2 and AVX2, in the same order. h_ is for half a
// block, which is one register in both.

#ifndef GEOZL_WAVELET_VEC_X86_H
#define GEOZL_WAVELET_VEC_X86_H

#define VEC_SSE2 VEC_INLINE
#define VEC_AVX2 GEOZL_TARGET_AVX2 VEC_INLINE

typedef __m128i H;
typedef __m256i V_avx2;
typedef struct {
  __m128i a, b;
} V_sse2;

// halves, which both sets share

VEC_SSE2 H h_load(const void *p) { return _mm_loadu_si128((const __m128i *)p); }
VEC_SSE2 H h_load8(const void *p) {
  return _mm_loadl_epi64((const __m128i *)p);
}
VEC_SSE2 void h_store(void *p, H v) { _mm_storeu_si128((__m128i *)p, v); }
VEC_SSE2 void h_store8(void *p, H v) { _mm_storel_epi64((__m128i *)p, v); }
#define h_zero _mm_setzero_si128
#define h_set8(x) _mm_set1_epi8((char)(x))
#define h_and _mm_and_si128
#define h_or _mm_or_si128
#define h_xor _mm_xor_si128
#define h_andnot _mm_andnot_si128
#define h_add8 _mm_add_epi8
#define h_sub8 _mm_sub_epi8
#define h_sat_sub_u8 _mm_subs_epu8
#define h_min_u8 _mm_min_epu8
#define h_eq8 _mm_cmpeq_epi8
#define h_gt8 _mm_cmpgt_epi8
#define h_shl16 _mm_slli_epi16
#define h_shr16 _mm_srli_epi16
#define h_zip_lo8 _mm_unpacklo_epi8
#define h_zip_hi8 _mm_unpackhi_epi8
#define h_zip_lo64 _mm_unpacklo_epi64
#define h_zip_hi64 _mm_unpackhi_epi64
#define h_shl64 _mm_slli_epi64
VEC_SSE2 H h_two64(uint64_t a, uint64_t b) {
  return _mm_set_epi64x((long long)b, (long long)a);
}
VEC_SSE2 void h_sums8(size_t to[2], H v) {
  v = _mm_sad_epu8(v, h_zero());
  to[0] = (size_t)_mm_cvtsi128_si64(v);
  to[1] = (size_t)_mm_cvtsi128_si64(h_zip_hi64(v, v));
}
VEC_SSE2 unsigned h_mask8(H v) { return (unsigned)_mm_movemask_epi8(v); }
VEC_SSE2 int h_any(H v) { return h_mask8(h_eq8(v, h_zero())) != 0xffff; }

// What SSE2 does not have as an instruction

VEC_SSE2 H sse2_select(H a, H b, H m) {
  return h_or(h_and(m, b), h_andnot(m, a));
}
VEC_SSE2 H sse2_mul32(H a, H b) {
  const H even = _mm_mul_epu32(a, b);
  const H odd = _mm_mul_epu32(_mm_srli_epi64(a, 32), _mm_srli_epi64(b, 32));
  return _mm_unpacklo_epi32(_mm_shuffle_epi32(even, 8),
                            _mm_shuffle_epi32(odd, 8));
}
VEC_SSE2 H sse2_mulr16(H a, H b) {
  const H low = _mm_srli_epi16(_mm_mullo_epi16(a, b), 14);
  return _mm_add_epi16(_mm_slli_epi16(_mm_mulhi_epi16(a, b), 1),
                       _mm_avg_epu16(low, h_zero()));
}
VEC_SSE2 H sse2_abs8(H a) { return _mm_min_epu8(a, _mm_sub_epi8(h_zero(), a)); }
VEC_SSE2 H sse2_abs16(H a) {
  return _mm_max_epi16(a, _mm_sub_epi16(h_zero(), a));
}
VEC_SSE2 H sse2_abs32(H a) {
  const H m = _mm_srai_epi32(a, 31);
  return _mm_sub_epi32(h_xor(a, m), m);
}
VEC_SSE2 H sse2_sign8(H a, H s) {
  const H minus = h_gt8(h_zero(), s);
  a = h_andnot(h_eq8(s, h_zero()), a);
  return h_sub8(h_xor(a, minus), minus);
}
VEC_SSE2 H sse2_max_s8(H a, H b) { return sse2_select(b, a, h_gt8(a, b)); }
VEC_SSE2 H sse2_min_u16(H a, H b) {
  return _mm_sub_epi16(a, _mm_subs_epu16(a, b));
}
VEC_SSE2 H sse2_max_u16(H a, H b) {
  return _mm_add_epi16(b, _mm_subs_epu16(a, b));
}
VEC_SSE2 H sse2_min_s32(H a, H b) {
  return sse2_select(a, b, _mm_cmpgt_epi32(a, b));
}
VEC_SSE2 H sse2_max_s32(H a, H b) {
  return sse2_select(b, a, _mm_cmpgt_epi32(a, b));
}
VEC_SSE2 H sse2_over_u32(H a, H b) {
  const H top = _mm_set1_epi32(INT32_MIN);
  return _mm_cmpgt_epi32(h_xor(a, top), h_xor(b, top));
}
VEC_SSE2 H sse2_min_u32(H a, H b) {
  return sse2_select(a, b, sse2_over_u32(a, b));
}
VEC_SSE2 H sse2_max_u32(H a, H b) {
  return sse2_select(b, a, sse2_over_u32(a, b));
}
VEC_SSE2 H sse2_pack_u32(H a, H b) {
  const H half = _mm_set1_epi32(32768);
  a = _mm_sub_epi32(h_andnot(_mm_srai_epi32(a, 31), a), half);
  b = _mm_sub_epi32(h_andnot(_mm_srai_epi32(b, 31), b), half);
  return _mm_add_epi16(_mm_packs_epi32(a, b), _mm_set1_epi16(INT16_MIN));
}

// X86_1 and X86_2 define a name for both sets, from what it does to a register
// of each one.
#define X86_1(name, avx2, sse2)                                                \
  VEC_AVX2 V_avx2 name##_avx2(V_avx2 a) { return avx2(a); }                    \
  VEC_SSE2 V_sse2 name##_sse2(V_sse2 a) {                                      \
    return (V_sse2){sse2(a.a), sse2(a.b)};                                     \
  }
#define X86_2(name, avx2, sse2)                                                \
  VEC_AVX2 V_avx2 name##_avx2(V_avx2 a, V_avx2 b) { return avx2(a, b); }       \
  VEC_SSE2 V_sse2 name##_sse2(V_sse2 a, V_sse2 b) {                            \
    return (V_sse2){sse2(a.a, b.a), sse2(a.b, b.b)};                           \
  }
#define X86_SHIFT(name, op)                                                    \
  VEC_AVX2 V_avx2 name##_avx2(V_avx2 a, int n) { return _mm256_##op(a, n); }   \
  VEC_SSE2 V_sse2 name##_sse2(V_sse2 a, int n) {                               \
    return (V_sse2){_mm_##op(a.a, n), _mm_##op(a.b, n)};                       \
  }
#define X86_SIMPLE(name, x86, neon, type) X86_2(name, _mm256_##x86, _mm_##x86)

// clang-format off
X86_1(v_abs8,    _mm256_abs_epi8,     sse2_abs8)
X86_1(v_abs16,   _mm256_abs_epi16,    sse2_abs16)
X86_1(v_abs32,   _mm256_abs_epi32,    sse2_abs32)
X86_2(v_and,     _mm256_and_si256,    h_and)
X86_2(v_or,      _mm256_or_si256,     h_or)
X86_2(v_xor,     _mm256_xor_si256,    h_xor)
X86_2(v_andnot,  _mm256_andnot_si256, h_andnot)
X86_2(v_mul32,   _mm256_mullo_epi32,  sse2_mul32)
X86_2(v_mulr16,  _mm256_mulhrs_epi16, sse2_mulr16)
X86_2(v_max_s8,  _mm256_max_epi8,     sse2_max_s8)
X86_2(v_min_u16, _mm256_min_epu16,    sse2_min_u16)
X86_2(v_max_u16, _mm256_max_epu16,    sse2_max_u16)
X86_2(v_min_s32, _mm256_min_epi32,    sse2_min_s32)
X86_2(v_max_s32, _mm256_max_epi32,    sse2_max_s32)
X86_2(v_min_u32, _mm256_min_epu32,    sse2_min_u32)
X86_2(v_max_u32, _mm256_max_epu32,    sse2_max_u32)
X86_SHIFT(v_shl16,  slli_epi16)
X86_SHIFT(v_shr16,  srli_epi16)
X86_SHIFT(v_sar16,  srai_epi16)
X86_SHIFT(v_shl32,  slli_epi32)
X86_SHIFT(v_shr32,  srli_epi32)
X86_SHIFT(v_sar32,  srai_epi32)
VEC_SIMPLE(X86_SIMPLE)
// clang-format on

// whole blocks

VEC_AVX2 V_avx2 v_load_avx2(const void *p) {
  return _mm256_loadu_si256((const __m256i *)p);
}
VEC_SSE2 V_sse2 v_load_sse2(const void *p) {
  return (V_sse2){h_load(p), h_load((const char *)p + 16)};
}
// GCC folds a load into every use and would read it again for each one.
VEC_AVX2 V_avx2 v_hold_avx2(V_avx2 a) {
  __asm__("" : "+x"(a));
  return a;
}
VEC_SSE2 V_sse2 v_hold_sse2(V_sse2 a) { return a; }
VEC_AVX2 void v_store_avx2(void *p, V_avx2 a) {
  _mm256_storeu_si256((__m256i *)p, a);
}
VEC_SSE2 void v_store_sse2(void *p, V_sse2 a) {
  h_store(p, a.a);
  h_store((char *)p + 16, a.b);
}
VEC_AVX2 H v_low_avx2(V_avx2 a) { return _mm256_castsi256_si128(a); }
VEC_AVX2 H v_high_avx2(V_avx2 a) { return _mm256_extracti128_si256(a, 1); }
VEC_AVX2 V_avx2 v_join_avx2(H a, H b) {
  return _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1);
}
VEC_SSE2 H v_low_sse2(V_sse2 a) { return a.a; }
VEC_SSE2 H v_high_sse2(V_sse2 a) { return a.b; }
VEC_SSE2 V_sse2 v_join_sse2(H a, H b) { return (V_sse2){a, b}; }
VEC_AVX2 V_avx2 v_zero_avx2(void) { return _mm256_setzero_si256(); }
VEC_SSE2 V_sse2 v_zero_sse2(void) { return (V_sse2){h_zero(), h_zero()}; }
#define X86_SET(name, op, type)                                                \
  VEC_AVX2 V_avx2 name##_avx2(int x) { return _mm256_##op((type)x); }          \
  VEC_SSE2 V_sse2 name##_sse2(int x) {                                         \
    return (V_sse2){_mm_##op((type)x), _mm_##op((type)x)};                     \
  }
X86_SET(v_set8, set1_epi8, char)
X86_SET(v_set16, set1_epi16, short)
X86_SET(v_set32, set1_epi32, int)
VEC_AVX2 V_avx2 v_select_avx2(V_avx2 a, V_avx2 b, V_avx2 m) {
  return _mm256_blendv_epi8(a, b, m);
}
VEC_SSE2 V_sse2 v_select_sse2(V_sse2 a, V_sse2 b, V_sse2 m) {
  return (V_sse2){sse2_select(a.a, b.a, m.a), sse2_select(a.b, b.b, m.b)};
}
VEC_AVX2 int v_any_avx2(V_avx2 a) { return !_mm256_testz_si256(a, a); }
VEC_SSE2 int v_any_sse2(V_sse2 a) { return h_any(h_or(a.a, a.b)); }

// other sizes

VEC_AVX2 V_avx2 v_wide_s8_avx2(H a) { return _mm256_cvtepi8_epi16(a); }
VEC_AVX2 V_avx2 v_wide_u8_avx2(H a) { return _mm256_cvtepu8_epi16(a); }
VEC_AVX2 V_avx2 v_wide_s16_avx2(H a) { return _mm256_cvtepi16_epi32(a); }
VEC_AVX2 V_avx2 v_wide_u16_avx2(H a) { return _mm256_cvtepu16_epi32(a); }
VEC_SSE2 V_sse2 v_wide_s8_sse2(H a) {
  return (V_sse2){_mm_srai_epi16(_mm_unpacklo_epi8(a, a), 8),
                  _mm_srai_epi16(_mm_unpackhi_epi8(a, a), 8)};
}
VEC_SSE2 V_sse2 v_wide_u8_sse2(H a) {
  return (V_sse2){_mm_unpacklo_epi8(a, h_zero()),
                  _mm_unpackhi_epi8(a, h_zero())};
}
VEC_SSE2 V_sse2 v_wide_s16_sse2(H a) {
  return (V_sse2){_mm_srai_epi32(_mm_unpacklo_epi16(a, a), 16),
                  _mm_srai_epi32(_mm_unpackhi_epi16(a, a), 16)};
}
VEC_SSE2 V_sse2 v_wide_u16_sse2(H a) {
  return (V_sse2){_mm_unpacklo_epi16(a, h_zero()),
                  _mm_unpackhi_epi16(a, h_zero())};
}

// AVX2 packs in both halves of a register apart.
#define X86_PACK(name, wide, half)                                             \
  VEC_AVX2 V_avx2 name##_avx2(V_avx2 a, V_avx2 b) {                            \
    return _mm256_permute4x64_epi64(wide(a, b), 0xd8);                         \
  }                                                                            \
  VEC_SSE2 V_sse2 name##_sse2(V_sse2 a, V_sse2 b) {                            \
    return (V_sse2){half(a.a, a.b), half(b.a, b.b)};                           \
  }
X86_PACK(v_pack_s32, _mm256_packs_epi32, _mm_packs_epi32)
X86_PACK(v_pack_u32, _mm256_packus_epi32, sse2_pack_u32)
X86_PACK(v_pack_s16, _mm256_packs_epi16, _mm_packs_epi16)
VEC_AVX2 V_avx2 v_low16_avx2(V_avx2 a, V_avx2 b) {
  const __m256i low = _mm256_set1_epi32(0xffff);
  return v_pack_u32_avx2(_mm256_and_si256(a, low), _mm256_and_si256(b, low));
}
VEC_SSE2 V_sse2 v_low16_sse2(V_sse2 a, V_sse2 b) {
  return v_pack_s32_sse2(v_sar32_sse2(v_shl32_sse2(a, 16), 16),
                         v_sar32_sse2(v_shl32_sse2(b, 16), 16));
}
VEC_AVX2 H h_pack_s16_avx2(V_avx2 a) {
  return _mm_packs_epi16(v_low_avx2(a), v_high_avx2(a));
}
VEC_AVX2 H h_pack_u16_avx2(V_avx2 a) {
  return _mm_packus_epi16(v_low_avx2(a), v_high_avx2(a));
}
VEC_SSE2 H h_pack_s16_sse2(V_sse2 a) { return _mm_packs_epi16(a.a, a.b); }
VEC_SSE2 H h_pack_u16_sse2(V_sse2 a) { return _mm_packus_epi16(a.a, a.b); }

// halves

X86_2(v_zip_lo64, _mm256_unpacklo_epi64, _mm_unpacklo_epi64)
X86_2(v_zip_hi64, _mm256_unpackhi_epi64, _mm_unpackhi_epi64)
VEC_AVX2 V_avx2 v_lows_avx2(V_avx2 a, V_avx2 b) {
  return _mm256_permute2x128_si256(a, b, 0x20);
}
VEC_AVX2 V_avx2 v_highs_avx2(V_avx2 a, V_avx2 b) {
  return _mm256_permute2x128_si256(a, b, 0x31);
}
VEC_SSE2 V_sse2 v_lows_sse2(V_sse2 a, V_sse2 b) { return (V_sse2){a.a, b.a}; }
VEC_SSE2 V_sse2 v_highs_sse2(V_sse2 a, V_sse2 b) { return (V_sse2){a.b, b.b}; }

// products

// The weight goes up 17 bits, then the high halves of the 64 bit products are
// the results.
VEC_AVX2 V_avx2 v_mulr15_avx2(V_avx2 d, H a) {
  const __m256i half = _mm256_set1_epi64x((long long)1 << 31);
  const __m256i w = _mm256_slli_epi32(_mm256_cvtepi16_epi32(a), 17);
  const __m256i even = _mm256_add_epi64(_mm256_mul_epi32(d, w), half);
  const __m256i odd = _mm256_add_epi64(
      _mm256_mul_epi32(_mm256_srli_epi64(d, 32), _mm256_srli_epi64(w, 32)),
      half);
  return _mm256_blend_epi32(_mm256_srli_epi64(even, 32), odd, 0xaa);
}
// d is 65536 h + l + 32768. The products with h and with l add up apart.
VEC_SSE2 V_sse2 v_mulr15_sse2(V_sse2 d, H a) {
  const H zero = h_zero(), flip = _mm_set1_epi32(32768);
  const H half = _mm_set1_epi32(16384);
  H w[2] = {_mm_unpacklo_epi16(zero, a), _mm_unpackhi_epi16(zero, a)};
  H x[2] = {d.a, d.b};
  for (int i = 0; i < 2; ++i) {
    const H h = _mm_madd_epi16(x[i], w[i]);
    const H l = _mm_madd_epi16(h_xor(x[i], flip), _mm_srli_epi32(w[i], 16));
    x[i] = _mm_add_epi32(_mm_add_epi32(h, h), _mm_srai_epi32(w[i], 16));
    x[i] = _mm_add_epi32(x[i], _mm_srai_epi32(_mm_add_epi32(l, half), 15));
  }
  return (V_sse2){x[0], x[1]};
}

X86_2(v_sign8, _mm256_sign_epi8, sse2_sign8)
VEC_AVX2 void v_mul_wide_avx2(V_avx2 to[2], V_avx2 a, int b) {
  const __m256i w = _mm256_set1_epi32(b & 0xffff);
  to[0] = _mm256_madd_epi16(v_wide_s16_avx2(v_low_avx2(a)), w);
  to[1] = _mm256_madd_epi16(v_wide_s16_avx2(v_high_avx2(a)), w);
}
VEC_SSE2 void v_mul_wide_sse2(V_sse2 to[2], V_sse2 a, int b) {
  const H w = _mm_set1_epi32(b & 0xffff), zero = h_zero();
  to[0].a = _mm_madd_epi16(_mm_unpacklo_epi16(a.a, zero), w);
  to[0].b = _mm_madd_epi16(_mm_unpackhi_epi16(a.a, zero), w);
  to[1].a = _mm_madd_epi16(_mm_unpacklo_epi16(a.b, zero), w);
  to[1].b = _mm_madd_epi16(_mm_unpackhi_epi16(a.b, zero), w);
}

// sums of products

// The two numbers of a column are in one lane of 32 bits.
VEC_AVX2 V_avx2 v_duo32_avx2(V_avx2 a, V_avx2 b, int at) {
  return _mm256_blend_epi16(_mm256_srli_epi32(a, at),
                            _mm256_slli_epi32(b, 16 - at), 0xaa);
}
VEC_SSE2 V_sse2 v_duo32_sse2(V_sse2 a, V_sse2 b, int at) {
  const V_sse2 low = v_set32_sse2(0xffff);
  a = v_and_sse2(v_shr32_sse2(a, at), low);
  return v_or_sse2(a, v_andnot_sse2(low, v_shl32_sse2(b, 16 - at)));
}
VEC_AVX2 V_avx2 v_duo_of_avx2(V_avx2 pairs) { return pairs; }
VEC_SSE2 V_sse2 v_duo_of_sse2(V_sse2 pairs) { return pairs; }
VEC_INLINE int vec_two(int a, int b) {
  return (int)(((uint32_t)a & 0xffff) | (uint32_t)b << 16);
}
VEC_AVX2 V_avx2 v_duo_set_avx2(int a, int b) {
  return v_set32_avx2(vec_two(a, b));
}
VEC_SSE2 V_sse2 v_duo_set_sse2(int a, int b) {
  return v_set32_sse2(vec_two(a, b));
}
VEC_AVX2 V_avx2 v_madd_avx2(V_avx2 sum, V_avx2 duo, V_avx2 w) {
  return _mm256_add_epi32(sum, _mm256_madd_epi16(duo, w));
}
VEC_SSE2 V_sse2 v_madd_sse2(V_sse2 sum, V_sse2 duo, V_sse2 w) {
  return (V_sse2){_mm_add_epi32(sum.a, _mm_madd_epi16(duo.a, w.a)),
                  _mm_add_epi32(sum.b, _mm_madd_epi16(duo.b, w.b))};
}

// With AVX2 the first block gets the columns 0 to 3 and 8 to 11.
VEC_AVX2 void v_duo16_avx2(V_avx2 to[2], V_avx2 a, V_avx2 b) {
  to[0] = _mm256_unpacklo_epi16(a, b);
  to[1] = _mm256_unpackhi_epi16(a, b);
}
VEC_SSE2 void v_duo16_sse2(V_sse2 to[2], V_sse2 a, V_sse2 b) {
  to[0].a = _mm_unpacklo_epi16(a.a, b.a);
  to[0].b = _mm_unpackhi_epi16(a.a, b.a);
  to[1].a = _mm_unpacklo_epi16(a.b, b.b);
  to[1].b = _mm_unpackhi_epi16(a.b, b.b);
}
VEC_AVX2 void v_undo_avx2(V_avx2 v[2]) {
  const __m256i a = v_lows_avx2(v[0], v[1]);
  v[1] = v_highs_avx2(v[0], v[1]);
  v[0] = a;
}
VEC_SSE2 void v_undo_sse2(V_sse2 v[2]) { (void)v; }
VEC_AVX2 V_avx2 v_undo_pack_avx2(const V_avx2 v[2]) {
  return _mm256_packs_epi32(v[0], v[1]);
}
VEC_SSE2 V_sse2 v_undo_pack_sse2(const V_sse2 v[2]) {
  return v_pack_s32_sse2(v[0], v[1]);
}
VEC_AVX2 void v_undo_wide_avx2(V_avx2 to[2], V_avx2 a) {
  to[0] = _mm256_srai_epi32(_mm256_unpacklo_epi16(a, a), 16);
  to[1] = _mm256_srai_epi32(_mm256_unpackhi_epi16(a, a), 16);
}
VEC_SSE2 void v_undo_wide_sse2(V_sse2 to[2], V_sse2 a) {
  to[0] = v_wide_s16_sse2(a.a);
  to[1] = v_wide_s16_sse2(a.b);
}
VEC_AVX2 void v_undo_sums_avx2(uint32_t to[2], const V_avx2 v[2]) {
  __m256i s = _mm256_add_epi32(v[0], v[1]);
  s = _mm256_add_epi32(s, _mm256_shuffle_epi32(s, 0x4e));
  s = _mm256_add_epi32(s, _mm256_shuffle_epi32(s, 0xb1));
  to[0] = (uint32_t)_mm_cvtsi128_si32(v_low_avx2(s));
  to[1] = (uint32_t)_mm_cvtsi128_si32(v_high_avx2(s));
}
VEC_SSE2 void v_undo_sums_sse2(uint32_t to[2], const V_sse2 v[2]) {
  for (int i = 0; i < 2; ++i) {
    H s = _mm_add_epi32(v[i].a, v[i].b);
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0x4e));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0xb1));
    to[i] = (uint32_t)_mm_cvtsi128_si32(s);
  }
}
VEC_AVX2 void v_madd8_avx2(V_avx2 sum[2], V_avx2 a, V_avx2 b, int wa, int wb) {
  const __m256i w = _mm256_set1_epi16((short)(wa | wb << 8));
  sum[0] = _mm256_add_epi16(
      sum[0], _mm256_maddubs_epi16(w, _mm256_unpacklo_epi8(a, b)));
  sum[1] = _mm256_add_epi16(
      sum[1], _mm256_maddubs_epi16(w, _mm256_unpackhi_epi8(a, b)));
}
VEC_AVX2 void v_madd64_avx2(V_avx2 sum[2], V_avx2 a, V_avx2 b) {
  sum[0] = _mm256_add_epi64(sum[0], _mm256_mul_epi32(a, b));
  sum[1] =
      _mm256_add_epi64(sum[1], _mm256_mul_epi32(_mm256_srli_epi64(a, 32), b));
}
VEC_AVX2 V_avx2 v_round64_avx2(const V_avx2 v[2], int n) {
  const __m256i half = _mm256_set1_epi64x((long long)1 << (n - 1));
  return _mm256_blend_epi32(
      _mm256_srli_epi64(_mm256_add_epi64(v[0], half), n),
      _mm256_slli_epi64(_mm256_add_epi64(v[1], half), 32 - n), 0xaa);
}

// logarithms

VEC_AVX2 V_avx2 v_octave_avx2(V_avx2 a) {
  return _mm256_srli_epi32(_mm256_castps_si256(_mm256_cvtepi32_ps(a)), 21);
}
VEC_SSE2 V_sse2 v_octave_sse2(V_sse2 a) {
  return (V_sse2){_mm_srli_epi32(_mm_castps_si128(_mm_cvtepi32_ps(a.a)), 21),
                  _mm_srli_epi32(_mm_castps_si128(_mm_cvtepi32_ps(a.b)), 21)};
}
VEC_AVX2 V_avx2 v_octave16_avx2(V_avx2 a) {
  V_avx2 v[2];
  v_undo_wide_avx2(v, a);
  v[0] = v_octave_avx2(v[0]);
  v[1] = v_octave_avx2(v[1]);
  return v_undo_pack_avx2(v);
}
VEC_SSE2 V_sse2 v_octave16_sse2(V_sse2 a) {
  V_sse2 v[2];
  v_undo_wide_sse2(v, a);
  v[0] = v_octave_sse2(v[0]);
  v[1] = v_octave_sse2(v[1]);
  return v_undo_pack_sse2(v);
}
VEC_AVX2 V_avx2 v_octave8_avx2(V_avx2 a, V_avx2 b, V_avx2 c, V_avx2 d) {
  const __m256i low = _mm256_set1_epi16(255);
  a = _mm256_packus_epi32(v_octave_avx2(a), v_octave_avx2(b));
  c = _mm256_packus_epi32(v_octave_avx2(c), v_octave_avx2(d));
  a = _mm256_packus_epi16(_mm256_and_si256(a, low), _mm256_and_si256(c, low));
  return _mm256_permutevar8x32_epi32(a,
                                     _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7));
}

// tables

// The entry of a table of 8 for every column, a class has side columns.
typedef __m256i V_columns_avx2;
VEC_AVX2 V_columns_avx2 v_columns_avx2(const uint8_t *class, int side) {
  int32_t at[8];
  for (int i = 0; i < 8; ++i)
    at[i] = class[i / side];
  return v_load_avx2(at);
}
VEC_AVX2 V_avx2 v_pick32_avx2(const int32_t t[8], V_columns_avx2 at) {
  return _mm256_permutevar8x32_epi32(v_load_avx2(t), at);
}
typedef struct {
  uint8_t at[4];
} V_columns_sse2;
VEC_SSE2 V_columns_sse2 v_columns_sse2(const uint8_t *class, int side) {
  V_columns_sse2 c;
  for (int i = 0; i < 4; ++i)
    c.at[i] = class[2 * i / side];
  return c;
}
VEC_SSE2 V_sse2 v_pick32_sse2(const int32_t t[8], V_columns_sse2 c) {
  const int a = t[c.at[0]], b = t[c.at[1]], d = t[c.at[2]], e = t[c.at[3]];
  return (V_sse2){_mm_setr_epi32(a, a, b, b), _mm_setr_epi32(d, d, e, e)};
}

VEC_AVX2 H h_look_avx2(H t, H at) { return _mm_shuffle_epi8(t, at); }
VEC_AVX2 H h_look16_avx2(const uint8_t *p, const uint8_t at[16]) {
  return _mm_shuffle_epi8(h_load(p), h_load(at));
}
VEC_SSE2 H h_look16_sse2(const uint8_t *p, const uint8_t at[16]) {
  uint16_t w[8];
  for (int i = 0; i < 8; ++i)
    memcpy(&w[i], p + (at[2 * i] & 15), 2);
  return _mm_setr_epi16((short)w[0], (short)w[1], (short)w[2], (short)w[3],
                        (short)w[4], (short)w[5], (short)w[6], (short)w[7]);
}
VEC_AVX2 H h_look32_avx2(const uint8_t t[32], H at) {
  return _mm_blendv_epi8(_mm_shuffle_epi8(h_load(t), at),
                         _mm_shuffle_epi8(h_load(t + 16), at), h_shl16(at, 3));
}
VEC_AVX2 H h_look64_avx2(const uint8_t t[64], H at) {
  return _mm_blendv_epi8(h_look32_avx2(t, at), h_look32_avx2(t + 32, at),
                         h_shl16(at, 2));
}

// n is 64 or 256
VEC_AVX2 V_avx2 v_look_avx2(const uint8_t *t, int n, V_avx2 at) {
  const __m256i low = _mm256_and_si256(at, _mm256_set1_epi8(15));
  __m256i v[16];
  int shift = 3;
  n /= 16;
  for (int i = 0; i < n; ++i)
    v[i] = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(h_load(t + 16 * i)),
                               low);
  for (n /= 2; n > 0; n /= 2, --shift) {
    const __m256i bit = _mm256_slli_epi16(at, shift);
    for (int i = 0; i < n; ++i)
      v[i] = _mm256_blendv_epi8(v[2 * i], v[2 * i + 1], bit);
  }
  return v[0];
}
VEC_AVX2 V_avx2 v_look32_avx2(const uint8_t *a, const uint8_t *b, H at) {
  const __m256i k = v_join_avx2(at, at);
  const __m256i low = _mm256_add_epi8(k, _mm256_set1_epi8(0x70));
  const __m256i high = _mm256_sub_epi8(k, _mm256_set1_epi8(16));
  return _mm256_or_si256(
      _mm256_shuffle_epi8(v_join_avx2(h_load(a), h_load(b)), low),
      _mm256_shuffle_epi8(v_join_avx2(h_load(a + 16), h_load(b + 16)), high));
}

// The two halves of a block apart, and squares that turn

VEC_AVX2 V_avx2 v_look16_avx2(V_avx2 t, V_avx2 at) {
  return _mm256_shuffle_epi8(t, at);
}
VEC_AVX2 V_avx2 v_unzip8_avx2(V_avx2 a, V_avx2 b) {
  return _mm256_packs_epi16(a, b);
}
VEC_AVX2 V_avx2 v_swap32_avx2(V_avx2 a) {
  return _mm256_shuffle_epi32(a, 0xb1);
}
VEC_AVX2 V_avx2 v_swap64_avx2(V_avx2 a) {
  return _mm256_shuffle_epi32(a, 0x4e);
}
VEC_AVX2 V_avx2 v_half_avx2(H a) { return _mm256_castsi128_si256(a); }
VEC_AVX2 V_avx2 v_least_u16_avx2(H a) {
  return _mm256_broadcastw_epi16(_mm_minpos_epu16(a));
}
VEC_AVX2 V_avx2 v_split8_avx2(V_avx2 a) {
  const H even =
      _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15);
  return _mm256_permute4x64_epi64(
      _mm256_shuffle_epi8(a, _mm256_broadcastsi128_si256(even)), 0xd8);
}
VEC_AVX2 V_avx2 v_split16_avx2(V_avx2 a) {
  const H even =
      _mm_setr_epi8(0, 1, 4, 5, 8, 9, 12, 13, 2, 3, 6, 7, 10, 11, 14, 15);
  return _mm256_permute4x64_epi64(
      _mm256_shuffle_epi8(a, _mm256_broadcastsi128_si256(even)), 0xd8);
}
VEC_AVX2 V_avx2 v_low32_avx2(V_avx2 a, V_avx2 b) {
  return _mm256_permute4x64_epi64(
      _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(a),
                                            _mm256_castsi256_ps(b), 0x88)),
      0xd8);
}

// 16 entries of four numbers, and the numbers turned to four blocks
VEC_SSE2 H h_two8(const void *a, const void *b) {
  return h_zip_lo64(h_load8(a), h_load8(b));
}
#define X86_FETCH4(isa, ATTRIBUTES)                                            \
  ATTRIBUTES void v_fetch4_##isa(V_##isa to[4], const void *table,             \
                                 V_##isa index) {                              \
    const uint64_t *t = table;                                                 \
    uint16_t i[16];                                                            \
    V_##isa a[4], b[4];                                                        \
    v_store_##isa(i, index);                                                   \
    for (int k = 0; k < 4; ++k)                                                \
      a[k] = v_join_##isa(h_two8(t + i[2 * k], t + i[2 * k + 1]),              \
                          h_two8(t + i[2 * k + 8], t + i[2 * k + 9]));         \
    for (int k = 0; k < 4; k += 2) {                                           \
      const V_##isa x = v_zip_lo16_##isa(a[k], a[k + 1]);                      \
      const V_##isa y = v_zip_hi16_##isa(a[k], a[k + 1]);                      \
      b[k] = v_zip_lo16_##isa(x, y);                                           \
      b[k + 1] = v_zip_hi16_##isa(x, y);                                       \
    }                                                                          \
    to[0] = v_zip_lo64_##isa(b[0], b[2]);                                      \
    to[1] = v_zip_hi64_##isa(b[0], b[2]);                                      \
    to[2] = v_zip_lo64_##isa(b[1], b[3]);                                      \
    to[3] = v_zip_hi64_##isa(b[1], b[3]);                                      \
  }

X86_FETCH4(sse2, VEC_SSE2)
X86_FETCH4(avx2, VEC_AVX2)

// a number for a whole block

VEC_AVX2 unsigned v_mask16_avx2(V_avx2 a) {
  return h_mask8(h_pack_s16_avx2(a));
}
VEC_SSE2 unsigned v_mask16_sse2(V_sse2 a) {
  return h_mask8(h_pack_s16_sse2(a));
}

// In registers, gcc keeps what goes to an array in memory all along.
#define X86_MOST(name, op, type)                                               \
  VEC_SSE2 type h_##name(H v) {                                                \
    v = op(v, _mm_shuffle_epi32(v, 0x4e));                                     \
    return (type)_mm_cvtsi128_si32(op(v, _mm_shuffle_epi32(v, 0xb1)));         \
  }                                                                            \
  VEC_AVX2 type name##_avx2(V_avx2 v) {                                        \
    return h_##name(op(v_low_avx2(v), v_high_avx2(v)));                        \
  }                                                                            \
  VEC_SSE2 type name##_sse2(V_sse2 v) { return h_##name(op(v.a, v.b)); }
X86_MOST(v_least_s32, sse2_min_s32, int32_t)
X86_MOST(v_most_s32, sse2_max_s32, int32_t)
X86_MOST(v_most_u32, sse2_max_u32, uint32_t)
// Of numbers under 2^15
VEC_SSE2 int h_most16(H v) {
  v = _mm_max_epi16(v, _mm_srli_si128(v, 8));
  v = _mm_max_epi16(v, _mm_srli_si128(v, 4));
  return _mm_cvtsi128_si32(_mm_max_epi16(v, _mm_srli_si128(v, 2))) & 0xffff;
}
VEC_AVX2 int v_most16_avx2(V_avx2 v) {
  return h_most16(_mm_max_epi16(v_low_avx2(v), v_high_avx2(v)));
}
VEC_SSE2 int v_most16_sse2(V_sse2 v) {
  return h_most16(_mm_max_epi16(v.a, v.b));
}

#endif // GEOZL_WAVELET_VEC_X86_H
