#ifndef GEOZL_CTIDS_H
#define GEOZL_CTIDS_H

typedef enum {
  GEOZL_CTID_DELTA_W = 0x72D701,
  GEOZL_CTID_DELTA_N = 0x72D702,
  GEOZL_CTID_PLANAR = 0x72D703,
  GEOZL_CTID_DEINTERLEAVE = 0x72D704,
  GEOZL_CTID_MED = 0x72D705,
  GEOZL_CTID_AVERAGE = 0x72D706,
  GEOZL_CTID_WP_STATIC = 0x72D707,
  // 0x72D708..0x72D70B are retired and must not be reused.
  GEOZL_CTID_NODATA = 0x72D70C,
  GEOZL_CTID_PFOR = 0x72D70D,
  // 0x72D70E was a pre-baseline blocked-transpose experiment. Do not reuse it.
  // 0x72D70F was planar_zigzag, read by src/legacy until 1.0. Do not reuse it.
  GEOZL_CTID_PLANAR_ZIGZAG_PFOR = 0x72D710,
  // 0x72D711 was med_zigzag, read by src/legacy until 1.0. Do not reuse it.
  GEOZL_CTID_PLANAR_ZIGZAG_LANES = 0x72D712,
  GEOZL_CTID_LANES = 0x72D713,
  // 0x72D780 was quant, one codec carrying all three curves. Split into the
  // three below and retired, not reused.
  GEOZL_CTID_QUANT_LINEAR = 0x72D781,
  GEOZL_CTID_QUANT_LOG = 0x72D782,
  GEOZL_CTID_QUANT_SQRT = 0x72D783,
  GEOZL_CTID_WAVELET = 0x72D784,
} GeozlCtid;

// The retired ids above. The decoder registry fails to compile when a codec
// takes one.
#define GEOZL_CTID_RETIRED(X)                                                  \
  X(0x72D708) X(0x72D709) X(0x72D70A) X(0x72D70B) X(0x72D70E) X(0x72D70F)      \
  X(0x72D711) X(0x72D780)

#define GEOZL_CTID_FIRST 0x72D700
#define GEOZL_CTID_LOSSLESS_LAST 0x72D77F
#define GEOZL_CTID_LAST 0x72D7FF

#endif // GEOZL_CTIDS_H
