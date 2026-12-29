// The names of vec.h for NEON, in the same order. h_ is for half a block, which
// is one register.

#ifndef GEOZL_WAVELET_VEC_NEON_H
#define GEOZL_WAVELET_VEC_NEON_H

typedef uint8x16_t H;
typedef struct {
  uint8x16_t a, b;
} V_neon;

// halves

VEC_INLINE H h_load(const void *p) { return vld1q_u8((const uint8_t *)p); }
VEC_INLINE H h_load8(const void *p) {
  return vcombine_u8(vld1_u8((const uint8_t *)p), vdup_n_u8(0));
}
VEC_INLINE void h_store(void *p, H v) { vst1q_u8((uint8_t *)p, v); }
VEC_INLINE void h_store8(void *p, H v) {
  vst1_u8((uint8_t *)p, vget_low_u8(v));
}
#define h_zero() vdupq_n_u8(0)
#define h_set8(x) vdupq_n_u8((uint8_t)(x))
#define h_and vandq_u8
#define h_or vorrq_u8
#define h_xor veorq_u8
#define h_andnot(a, b) vbicq_u8(b, a)
#define h_add8 vaddq_u8
#define h_sub8 vsubq_u8
#define h_sat_sub_u8 vqsubq_u8
#define h_min_u8 vminq_u8
#define h_eq8 vceqq_u8
#define h_gt8(a, b) (H) vcgtq_s8((int8x16_t)(a), (int8x16_t)(b))
#define h_shl16(a, n) (H) vshlq_n_u16((uint16x8_t)(a), n)
#define h_shr16(a, n) (H) vshrq_n_u16((uint16x8_t)(a), n)
#define h_zip_lo8 vzip1q_u8
#define h_zip_hi8 vzip2q_u8
#define h_zip_lo64(a, b) (H) vzip1q_u64((uint64x2_t)(a), (uint64x2_t)(b))
#define h_zip_hi64(a, b) (H) vzip2q_u64((uint64x2_t)(a), (uint64x2_t)(b))
#define h_shl64(a, n) (H) vshlq_n_u64((uint64x2_t)(a), n)
VEC_INLINE H h_two64(uint64_t a, uint64_t b) {
  return (H)vcombine_u64(vcreate_u64(a), vcreate_u64(b));
}
VEC_INLINE void h_sums8(size_t to[2], H v) {
  const uint64x2_t sums = vpaddlq_u32(vpaddlq_u16(vpaddlq_u8(v)));
  to[0] = vgetq_lane_u64(sums, 0);
  to[1] = vgetq_lane_u64(sums, 1);
}
VEC_INLINE int h_any(H v) { return vmaxvq_u8(v) != 0; }

// NEON_1 and NEON_2 define a name from what it does to one register

#define NEON_1(name, op, type)                                                 \
  VEC_INLINE V_neon name##_neon(V_neon a) {                                    \
    return (V_neon){(H)op((type)a.a), (H)op((type)a.b)};                       \
  }
#define NEON_2(name, op, type)                                                 \
  VEC_INLINE V_neon name##_neon(V_neon a, V_neon b) {                          \
    return (V_neon){(H)op((type)a.a, (type)b.a), (H)op((type)a.b, (type)b.b)}; \
  }
// NEON shifts to the left, and with a count under 0 to the right
#define NEON_SHIFT(name, op, type, count)                                      \
  VEC_INLINE V_neon name##_neon(V_neon a, int n) {                             \
    return (V_neon){(H)op((type)a.a, count), (H)op((type)a.b, count)};         \
  }
#define NEON_SIMPLE(name, x86, neon, type) NEON_2(name, neon, type)

VEC_INLINE uint16x8_t neon_mulh_u16(uint16x8_t a, uint16x8_t b) {
  return vuzp2q_u16((uint16x8_t)vmull_u16(vget_low_u16(a), vget_low_u16(b)),
                    (uint16x8_t)vmull_high_u16(a, b));
}

// clang-format off
NEON_1(v_abs8,     vabsq_s8,      int8x16_t)
NEON_1(v_abs16,    vabsq_s16,     int16x8_t)
NEON_1(v_abs32,    vabsq_s32,     int32x4_t)
NEON_2(v_and,      vandq_u8,      H)
NEON_2(v_or,       vorrq_u8,      H)
NEON_2(v_xor,      veorq_u8,      H)
NEON_2(v_andnot,   h_andnot,      H)
NEON_2(v_mul32,    vmulq_u32,     uint32x4_t)
NEON_2(v_mulr16,   vqrdmulhq_s16, int16x8_t)
NEON_2(v_max_s8,   vmaxq_s8,      int8x16_t)
NEON_2(v_min_u16,  vminq_u16,     uint16x8_t)
NEON_2(v_max_u16,  vmaxq_u16,     uint16x8_t)
NEON_2(v_min_s32,  vminq_s32,     int32x4_t)
NEON_2(v_max_s32,  vmaxq_s32,     int32x4_t)
NEON_2(v_min_u32,  vminq_u32,     uint32x4_t)
NEON_2(v_max_u32,  vmaxq_u32,     uint32x4_t)
NEON_2(v_zip_lo64, h_zip_lo64,    H)
NEON_2(v_zip_hi64, h_zip_hi64,    H)
NEON_SHIFT(v_sar8,  vshlq_s8,  int8x16_t,  vdupq_n_s8((int8_t)-n))
NEON_SHIFT(v_shl16, vshlq_u16, uint16x8_t, vdupq_n_s16((int16_t)n))
NEON_SHIFT(v_shr16, vshlq_u16, uint16x8_t, vdupq_n_s16((int16_t)-n))
NEON_SHIFT(v_sar16, vshlq_s16, int16x8_t,  vdupq_n_s16((int16_t)-n))
NEON_SHIFT(v_shl32, vshlq_u32, uint32x4_t, vdupq_n_s32((int32_t)n))
NEON_SHIFT(v_shr32, vshlq_u32, uint32x4_t, vdupq_n_s32((int32_t)-n))
NEON_SHIFT(v_sar32, vshlq_s32, int32x4_t,  vdupq_n_s32((int32_t)-n))
VEC_SIMPLE(NEON_SIMPLE)
// clang-format on

// whole blocks

VEC_INLINE V_neon v_load_neon(const void *p) {
  return (V_neon){h_load(p), h_load((const char *)p + 16)};
}
VEC_INLINE V_neon v_hold_neon(V_neon a) { return a; }
VEC_INLINE void v_store_neon(void *p, V_neon a) {
  h_store(p, a.a);
  h_store((char *)p + 16, a.b);
}
VEC_INLINE H v_low_neon(V_neon a) { return a.a; }
VEC_INLINE H v_high_neon(V_neon a) { return a.b; }
VEC_INLINE V_neon v_join_neon(H a, H b) { return (V_neon){a, b}; }
VEC_INLINE V_neon v_zero_neon(void) { return v_join_neon(h_zero(), h_zero()); }
VEC_INLINE V_neon v_set8_neon(int x) {
  return v_join_neon(h_set8(x), h_set8(x));
}
VEC_INLINE V_neon v_set16_neon(int x) {
  const H a = (H)vdupq_n_s16((int16_t)x);
  return v_join_neon(a, a);
}
VEC_INLINE V_neon v_set32_neon(int x) {
  return v_join_neon((H)vdupq_n_s32(x), (H)vdupq_n_s32(x));
}
VEC_INLINE V_neon v_select_neon(V_neon a, V_neon b, V_neon m) {
  return (V_neon){vbslq_u8(m.a, b.a, a.a), vbslq_u8(m.b, b.b, a.b)};
}
VEC_INLINE int v_any_neon(V_neon a) { return h_any(h_or(a.a, a.b)); }

// other sizes

#define NEON_WIDE(name, op, type, low, bits)                                   \
  VEC_INLINE V_neon name##_neon(H a) {                                         \
    return (V_neon){(H)vmovl_##bits(low((type)a)),                             \
                    (H)vmovl_high_##bits((type)a)};                            \
  }
NEON_WIDE(v_wide_s8, vmovl_s8, int8x16_t, vget_low_s8, s8)
NEON_WIDE(v_wide_u8, vmovl_u8, uint8x16_t, vget_low_u8, u8)
NEON_WIDE(v_wide_s16, vmovl_s16, int16x8_t, vget_low_s16, s16)
NEON_WIDE(v_wide_u16, vmovl_u16, uint16x8_t, vget_low_u16, u16)

VEC_INLINE H h_pack_s16_neon(V_neon a) {
  return (H)vqmovn_high_s16(vqmovn_s16((int16x8_t)a.a), (int16x8_t)a.b);
}
VEC_INLINE H h_pack_u16_neon(V_neon a) {
  return vqmovun_high_s16(vqmovun_s16((int16x8_t)a.a), (int16x8_t)a.b);
}
VEC_INLINE H neon_pack_s32(V_neon a) {
  return (H)vqmovn_high_s32(vqmovn_s32((int32x4_t)a.a), (int32x4_t)a.b);
}
VEC_INLINE H neon_pack_u32(V_neon a) {
  return (H)vqmovun_high_s32(vqmovun_s32((int32x4_t)a.a), (int32x4_t)a.b);
}
VEC_INLINE V_neon v_pack_s16_neon(V_neon a, V_neon b) {
  return (V_neon){h_pack_s16_neon(a), h_pack_s16_neon(b)};
}
VEC_INLINE V_neon v_pack_s32_neon(V_neon a, V_neon b) {
  return (V_neon){neon_pack_s32(a), neon_pack_s32(b)};
}
VEC_INLINE V_neon v_pack_u32_neon(V_neon a, V_neon b) {
  return (V_neon){neon_pack_u32(a), neon_pack_u32(b)};
}
VEC_INLINE V_neon v_low16_neon(V_neon a, V_neon b) {
  return (V_neon){(H)vuzp1q_u16((uint16x8_t)a.a, (uint16x8_t)a.b),
                  (H)vuzp1q_u16((uint16x8_t)b.a, (uint16x8_t)b.b)};
}

// halves of blocks

VEC_INLINE V_neon v_lows_neon(V_neon a, V_neon b) { return (V_neon){a.a, b.a}; }
VEC_INLINE V_neon v_highs_neon(V_neon a, V_neon b) {
  return (V_neon){a.b, b.b};
}

// products

VEC_INLINE V_neon v_mulr15_neon(V_neon d, H a) {
  const int16x8_t w = (int16x8_t)a;
  return (V_neon){
      (H)vqrdmulhq_s32((int32x4_t)d.a, vshll_n_s16(vget_low_s16(w), 16)),
      (H)vqrdmulhq_s32((int32x4_t)d.b, vshll_high_n_s16(w, 16))};
}
VEC_INLINE V_neon v_sign8_neon(V_neon a, V_neon s) {
  const V_neon minus = v_sar8_neon(s, 7);
  a = v_and_neon(a, (V_neon){vtstq_u8(s.a, s.a), vtstq_u8(s.b, s.b)});
  return (V_neon){vsubq_u8(veorq_u8(a.a, minus.a), minus.a),
                  vsubq_u8(veorq_u8(a.b, minus.b), minus.b)};
}
VEC_INLINE void v_mul_wide_neon(V_neon to[2], V_neon a, int b) {
  const int16x8_t x = (int16x8_t)a.a, y = (int16x8_t)a.b;
  const int16_t w = (int16_t)b;
  to[0] =
      (V_neon){(H)vmull_n_s16(vget_low_s16(x), w), (H)vmull_high_n_s16(x, w)};
  to[1] =
      (V_neon){(H)vmull_n_s16(vget_low_s16(y), w), (H)vmull_high_n_s16(y, w)};
}

// sums of products

// One half has the first numbers of the 8 columns, the other the second.
VEC_INLINE V_neon v_duo_of_neon(V_neon pairs) {
  return (V_neon){(H)vuzp1q_u16((uint16x8_t)pairs.a, (uint16x8_t)pairs.b),
                  (H)vuzp2q_u16((uint16x8_t)pairs.a, (uint16x8_t)pairs.b)};
}
VEC_INLINE V_neon v_duo32_neon(V_neon a, V_neon b, int at) {
  if (at == 16)
    return (V_neon){v_duo_of_neon(a).b, v_duo_of_neon(b).b};
  return v_low16_neon(at ? v_shr32_neon(a, at) : a,
                      at ? v_shr32_neon(b, at) : b);
}
VEC_INLINE V_neon v_duo_set_neon(int a, int b) {
  return (V_neon){(H)vdupq_n_s16((int16_t)a), (H)vdupq_n_s16((int16_t)b)};
}
VEC_INLINE V_neon v_madd_neon(V_neon sum, V_neon duo, V_neon w) {
  const int16x8_t a = (int16x8_t)duo.a, wa = (int16x8_t)w.a;
  const int16x8_t b = (int16x8_t)duo.b, wb = (int16x8_t)w.b;
  int32x4_t lo = (int32x4_t)sum.a, hi = (int32x4_t)sum.b;
  lo = vmlal_s16(lo, vget_low_s16(a), vget_low_s16(wa));
  lo = vmlal_s16(lo, vget_low_s16(b), vget_low_s16(wb));
  hi = vmlal_high_s16(hi, a, wa);
  hi = vmlal_high_s16(hi, b, wb);
  return (V_neon){(H)lo, (H)hi};
}
VEC_INLINE void v_duo16_neon(V_neon to[2], V_neon a, V_neon b) {
  to[0] = (V_neon){a.a, b.a};
  to[1] = (V_neon){a.b, b.b};
}
VEC_INLINE void v_undo_neon(V_neon v[2]) { (void)v; }
VEC_INLINE V_neon v_undo_pack_neon(const V_neon v[2]) {
  return v_pack_s32_neon(v[0], v[1]);
}
VEC_INLINE void v_undo_wide_neon(V_neon to[2], V_neon a) {
  to[0] = v_wide_s16_neon(a.a);
  to[1] = v_wide_s16_neon(a.b);
}
VEC_INLINE void v_undo_sums_neon(uint32_t to[2], const V_neon v[2]) {
  for (int i = 0; i < 2; ++i)
    to[i] = vaddvq_u32(vaddq_u32((uint32x4_t)v[i].a, (uint32x4_t)v[i].b));
}

VEC_INLINE V_neon neon_add_mul8(V_neon sum, H a, int8x16_t w) {
  const int16x8_t lo = (int16x8_t)sum.a, hi = (int16x8_t)sum.b;
  return (V_neon){(H)vmlal_s8(lo, vget_low_s8((int8x16_t)a), vget_low_s8(w)),
                  (H)vmlal_high_s8(hi, (int8x16_t)a, w)};
}
VEC_INLINE void v_madd8_neon(V_neon sum[2], V_neon a, V_neon b, int wa,
                             int wb) {
  const int8x16_t x = vdupq_n_s8((int8_t)wa), y = vdupq_n_s8((int8_t)wb);
  sum[0] = neon_add_mul8(neon_add_mul8(sum[0], a.a, x), b.a, y);
  sum[1] = neon_add_mul8(neon_add_mul8(sum[1], a.b, x), b.b, y);
}
VEC_INLINE V_neon neon_add_mul32(V_neon sum, H a, H b) {
  const int32x4_t x = (int32x4_t)a, y = (int32x4_t)b;
  return (V_neon){
      (H)vmlal_s32((int64x2_t)sum.a, vget_low_s32(x), vget_low_s32(y)),
      (H)vmlal_high_s32((int64x2_t)sum.b, x, y)};
}
VEC_INLINE void v_madd64_neon(V_neon sum[2], V_neon a, V_neon b) {
  sum[0] = neon_add_mul32(sum[0], a.a, b.a);
  sum[1] = neon_add_mul32(sum[1], a.b, b.b);
}
VEC_INLINE H neon_round64(V_neon v, int n) {
  const int64x2_t down = vdupq_n_s64(-n);
  return (H)vuzp1q_s32((int32x4_t)vrshlq_s64((int64x2_t)v.a, down),
                       (int32x4_t)vrshlq_s64((int64x2_t)v.b, down));
}
VEC_INLINE V_neon v_round64_neon(const V_neon v[2], int n) {
  return (V_neon){neon_round64(v[0], n), neon_round64(v[1], n)};
}

// logarithms

VEC_INLINE V_neon v_octave_neon(V_neon a) {
  return (V_neon){
      (H)vshrq_n_u32((uint32x4_t)vcvtq_f32_s32((int32x4_t)a.a), 21),
      (H)vshrq_n_u32((uint32x4_t)vcvtq_f32_s32((int32x4_t)a.b), 21)};
}
VEC_INLINE H neon_octave16(uint16x8_t a) {
  const uint16x8_t above = vclzq_u16(a);
  const uint16x8_t top = vshlq_u16(a, (int16x8_t)above);
  return (H)vsubq_u16(vsraq_n_u16(vdupq_n_u16(564), top, 13),
                      vshlq_n_u16(above, 2));
}
VEC_INLINE V_neon v_octave16_neon(V_neon a) {
  return (V_neon){neon_octave16((uint16x8_t)a.a),
                  neon_octave16((uint16x8_t)a.b)};
}
VEC_INLINE H neon_octave8(V_neon a, V_neon b) {
#define NEON_FLOAT(v) (uint16x8_t) vcvtq_f32_s32((int32x4_t)(v))
  const uint16x8_t x = vuzp2q_u16(NEON_FLOAT(a.a), NEON_FLOAT(a.b));
  const uint16x8_t y = vuzp2q_u16(NEON_FLOAT(b.a), NEON_FLOAT(b.b));
#undef NEON_FLOAT
  return vshrn_high_n_u16(vshrn_n_u16(x, 5), y, 5);
}
VEC_INLINE V_neon v_octave8_neon(V_neon a, V_neon b, V_neon c, V_neon d) {
  return (V_neon){neon_octave8(a, b), neon_octave8(c, d)};
}

// tables

typedef struct {
  uint8_t at[4];
} V_columns_neon;
VEC_INLINE V_columns_neon v_columns_neon(const uint8_t *class, int side) {
  V_columns_neon c;
  for (int i = 0; i < 4; ++i)
    c.at[i] = class[2 * i / side];
  return c;
}
VEC_INLINE V_neon v_pick32_neon(const int32_t t[8], V_columns_neon c) {
  return (V_neon){
      (H)vcombine_s32(vdup_n_s32(t[c.at[0]]), vdup_n_s32(t[c.at[1]])),
      (H)vcombine_s32(vdup_n_s32(t[c.at[2]]), vdup_n_s32(t[c.at[3]]))};
}

VEC_INLINE H h_look_neon(H t, H at) { return vqtbl1q_u8(t, at); }
VEC_INLINE H h_look16_neon(const uint8_t *p, const uint8_t at[16]) {
  return vqtbl1q_u8(h_load(p), h_load(at));
}
VEC_INLINE H h_look32_neon(const uint8_t t[32], H at) {
  return vqtbl2q_u8(vld1q_u8_x2(t), at);
}
VEC_INLINE H h_look64_neon(const uint8_t t[64], H at) {
  return vqtbl4q_u8(vld1q_u8_x4(t), at);
}
VEC_INLINE H neon_look256(const uint8_t *t, H at) {
  H v = h_look64_neon(t, at);
  for (int i = 64; i < 256; i += 64)
    v = vqtbx4q_u8(v, vld1q_u8_x4(t + i), h_xor(at, h_set8(i)));
  return v;
}
VEC_INLINE V_neon v_look_neon(const uint8_t *t, int n, V_neon at) {
  return n == 64 ? (V_neon){h_look64_neon(t, at.a), h_look64_neon(t, at.b)}
                 : (V_neon){neon_look256(t, at.a), neon_look256(t, at.b)};
}
VEC_INLINE V_neon v_look32_neon(const uint8_t *a, const uint8_t *b, H at) {
  return (V_neon){h_look32_neon(a, at), h_look32_neon(b, at)};
}
VEC_INLINE V_neon v_look16_neon(V_neon t, V_neon at) {
  return (V_neon){vqtbl1q_u8(t.a, at.a), vqtbl1q_u8(t.b, at.b)};
}

VEC_INLINE void v_fetch4_neon(V_neon to[4], const void *table, V_neon index) {
  const uint16_t *t = table;
  uint16_t i[16];
  uint16x8_t a[8], b[8];
  v_store_neon(i, index);
  for (int k = 0; k < 8; ++k)
    a[k] = vcombine_u16(vld1_u16(t + 4 * i[2 * k]),
                        vld1_u16(t + 4 * i[2 * k + 1]));
  for (int k = 0; k < 8; k += 2) {
    b[k] = vuzp1q_u16(a[k], a[k + 1]);
    b[k + 1] = vuzp2q_u16(a[k], a[k + 1]);
  }
  to[0] = (V_neon){(H)vuzp1q_u16(b[0], b[2]), (H)vuzp1q_u16(b[4], b[6])};
  to[1] = (V_neon){(H)vuzp1q_u16(b[1], b[3]), (H)vuzp1q_u16(b[5], b[7])};
  to[2] = (V_neon){(H)vuzp2q_u16(b[0], b[2]), (H)vuzp2q_u16(b[4], b[6])};
  to[3] = (V_neon){(H)vuzp2q_u16(b[1], b[3]), (H)vuzp2q_u16(b[5], b[7])};
}

// squares that turn

VEC_INLINE V_neon v_unzip8_neon(V_neon a, V_neon b) {
  return (V_neon){vuzp1q_u8(a.a, b.a), vuzp1q_u8(a.b, b.b)};
}
VEC_INLINE V_neon v_swap32_neon(V_neon a) {
  return (V_neon){(H)vrev64q_u32((uint32x4_t)a.a),
                  (H)vrev64q_u32((uint32x4_t)a.b)};
}
VEC_INLINE V_neon v_swap64_neon(V_neon a) {
  return (V_neon){vextq_u8(a.a, a.a, 8), vextq_u8(a.b, a.b, 8)};
}
VEC_INLINE V_neon v_split8_neon(V_neon a) {
  return (V_neon){vuzp1q_u8(a.a, a.b), vuzp2q_u8(a.a, a.b)};
}
VEC_INLINE V_neon v_split16_neon(V_neon a) { return v_duo_of_neon(a); }
VEC_INLINE V_neon v_low32_neon(V_neon a, V_neon b) {
  return (V_neon){(H)vuzp1q_u32((uint32x4_t)a.a, (uint32x4_t)a.b),
                  (H)vuzp1q_u32((uint32x4_t)b.a, (uint32x4_t)b.b)};
}

// a number for a whole block

VEC_INLINE V_neon v_half_neon(H a) { return (V_neon){a, a}; }
VEC_INLINE V_neon v_least_u16_neon(H a) {
  return v_set16_neon(vminvq_u16((uint16x8_t)a));
}
VEC_INLINE unsigned v_mask16_neon(V_neon m) {
  const H bit = (H)vdupq_n_u64(0x8040201008040201);
  H b = vandq_u8(vuzp1q_u8(m.a, m.b), bit);
  b = vpaddq_u8(b, b);
  b = vpaddq_u8(b, b);
  b = vpaddq_u8(b, b);
  return vgetq_lane_u16((uint16x8_t)b, 0);
}
VEC_INLINE int v_most16_neon(V_neon v) {
  return vmaxvq_u16(vmaxq_u16((uint16x8_t)v.a, (uint16x8_t)v.b));
}
VEC_INLINE int32_t v_least_s32_neon(V_neon v) {
  return vminvq_s32(vminq_s32((int32x4_t)v.a, (int32x4_t)v.b));
}
VEC_INLINE int32_t v_most_s32_neon(V_neon v) {
  return vmaxvq_s32(vmaxq_s32((int32x4_t)v.a, (int32x4_t)v.b));
}
VEC_INLINE uint32_t v_most_u32_neon(V_neon v) {
  return vmaxvq_u32(vmaxq_u32((uint32x4_t)v.a, (uint32x4_t)v.b));
}

#endif // GEOZL_WAVELET_VEC_NEON_H
