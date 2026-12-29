#ifndef GEOZL_H
#define GEOZL_H

#include "geozl/chain.h"
#include "geozl/coeffs.h"
#include "geozl/ctids.h"
#include "geozl/dtype.h"
#include "geozl/export.h"
#include "geozl/quant_linear_params.h"
#include "geozl/quant_log_params.h"
#include "geozl/quant_sqrt_params.h"
#include "geozl/version.h"
#include "geozl/wavelet_params.h"

#include "openzl/zl_compressor.h"
#include "openzl/zl_ctransform.h"
#include "openzl/zl_dtransform.h"
#include "openzl/zl_errors.h"

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

// Register all geozl decoders in dctx.
GEOZL_API ZL_Report geozl_register_decoders(ZL_DCtx *dctx);

// Return a line of text when a decode on this thread used a codec that GeoZL
// 1.0 will not read, and NULL otherwise. That decode succeeds or fails like any
// other. Call this after each one, failed ones too, because a notice stays
// until this clears it. It covers geozl_2d_decompress_c, geozl_gpu_decode and
// the contexts that geozl_register_decoders set up.
GEOZL_API const char *geozl_legacy_notice(void);

// Register the decoder of geozl_node_wavelet so that it reads only some groups,
// bit k for group k, or all of them for 0. The planes of the others are filled
// with the sample that has no data in the frame. Call it before
// geozl_register_decoders, because OpenZL keeps the first decoder of a codec.
GEOZL_API ZL_Report geozl_register_wavelet(ZL_DCtx *dctx, uint32_t groups);

// Return nonzero when ctid is in geozl's reserved range.
GEOZL_API int geozl_owns_ctid(uint32_t ctid);
// Return nonzero when ctid is in geozl's lossy range.
GEOZL_API int geozl_ctid_is_lossy(uint32_t ctid);

// Build encoder nodes. width is in samples, and 0 or a width above the stream's
// length is one row. A predictor fails to encode a stream of partial rows.
// planes is the number of stacked images; predictors that read the previous row
// reset between planes. Planes that do not split into whole rows are one
// plane. Returns ZL_NODE_ILLEGAL on failure.
GEOZL_API ZL_NodeID geozl_node_delta_w(ZL_Compressor *c, uint32_t width);
GEOZL_API ZL_NodeID geozl_node_delta_n(ZL_Compressor *c, uint32_t width,
                                       uint32_t planes);
GEOZL_API ZL_NodeID geozl_node_planar(ZL_Compressor *c, uint32_t width,
                                      uint32_t planes);
GEOZL_API ZL_NodeID geozl_node_planar_zigzag_pfor(ZL_Compressor *c,
                                                  uint32_t width,
                                                  uint32_t planes);
// Planar, Zigzag, byte transpose and PivCo or PFOR per residual byte lane.
// A stream over 256 MiB is refused at compress.
GEOZL_API ZL_NodeID geozl_node_planar_zigzag_lanes(ZL_Compressor *c,
                                                   uint32_t width,
                                                   uint32_t planes);
// Byte transpose followed by PivCo or PFOR independently on every lane.
// A stream over 256 MiB is refused at compress.
GEOZL_API ZL_NodeID geozl_node_lanes(ZL_Compressor *c);
GEOZL_API ZL_NodeID geozl_node_med(ZL_Compressor *c, uint32_t width,
                                   uint32_t planes);
GEOZL_API ZL_NodeID geozl_node_average(ZL_Compressor *c, uint32_t width,
                                       uint32_t planes);
GEOZL_API ZL_NodeID geozl_node_wp_static(ZL_Compressor *c, uint32_t width,
                                         uint32_t planes);
GEOZL_API ZL_NodeID geozl_node_deinterleave(ZL_Compressor *c);
GEOZL_API ZL_NodeID geozl_node_pfor(ZL_Compressor *c);
// Build a quantizer node from the parameters stored in a frame header.
// geozl_node_quant finds those parameters from a bound and a tile.
// Returns ZL_NODE_ILLEGAL when c or params is NULL, dtype is not a
// geozl_dtype code, or params fail the check the codec's decoder applies.
GEOZL_API ZL_NodeID geozl_node_quant_linear(ZL_Compressor *c,
                                            const quant_linear_params *params,
                                            int dtype);
GEOZL_API ZL_NodeID geozl_node_quant_log(ZL_Compressor *c,
                                         const quant_log_params *params,
                                         int dtype);
GEOZL_API ZL_NodeID geozl_node_quant_sqrt(ZL_Compressor *c,
                                          const quant_sqrt_params *params,
                                          int dtype);

// Build the node of a lossy codec for the bands of satellite images. The stream
// holds planes rasters of dtype, uint16 or int16, in rows of width, 64 of them
// at most, and every plane goes in exactly one group. The planes of a group are
// coded together and may be predicted from groups before it. When all of them
// repeat their pixels up to 6 times in both directions, each one is coded once.
// The root mean square error is rmse at most in each tile the codec cuts, over
// the pixels of the group that have data, where those count once too. A
// sample with the bits nodataBits has no data and comes back as it was, no
// other one comes back with them, and none can be under it. The output is
// compressed, so its successor is store. Disable ZL_CParam_contentChecksum. A
// GPU reads the frames of uint16 with 0 for no data, and the CPU the others.
// Returns ZL_NODE_ILLEGAL when c is NULL, width is 0 or over 2^20, dtype is
// another one, or the groups break one of these rules or a limit in
// wavelet_params.h.
GEOZL_API ZL_NodeID geozl_node_wavelet(ZL_Compressor *c, uint32_t width,
                                       uint32_t planes,
                                       const wavelet_group *groups,
                                       size_t numGroups, int dtype,
                                       uint64_t nodataBits);

// Build the node of a quantizer, GEOZL_CODEC_QUANT_LINEAR to
// GEOZL_CODEC_QUANT_SQRT, with the grid that geozl_2d_compress_c would cut for
// the numElts samples of dtype in src. QUANT_SQRT without a and b fits them to
// src read as rows of width samples, and the others do not use width. In VALUE
// mode the samples with nodataBits stay out of the fit and the grid.
// The node does not fill holes, so put geozl_node_nodata in front of it, also
// for NaN. It does not check later tiles against src. Disable
// ZL_CParam_contentChecksum, because the decoded samples differ from the input.
// Returns ZL_NODE_ILLEGAL on failure, with details in errCtx.
GEOZL_API ZL_NodeID geozl_node_quant(ZL_Compressor *c, const geozl_codec *quant,
                                     uint32_t width, int dtype, int nodataMode,
                                     uint64_t nodataBits, const void *src,
                                     size_t numElts, char *errCtx,
                                     size_t errCtxSize);

// Missing-data handling. NAN applies to floating-point data; VALUE uses the
// caller-provided sentinel bits. VALUE_LOWEST is the same for geozl_node_nodata
// before geozl_node_wavelet. A hole there gets the lowest value of dtype, 0 for
// a float, and not a copy of a neighbour, which would count as a pixel.
typedef enum {
  GEOZL_NODATA_NONE = 0,
  GEOZL_NODATA_NAN = 1,
  GEOZL_NODATA_VALUE = 2,
  GEOZL_NODATA_VALUE_LOWEST = 3
} geozl_nodata_mode;

// Build a nodata node. Sentinel mode uses dtype to guard values that lossy
// stages may move onto valueBits. radius is their maximum error; use 0 for a
// lossless path and INFINITY when it is unknown. In NaN mode a radius of 0
// keeps every NaN's bits, and any other marks every NaN as a hole.
GEOZL_API ZL_NodeID geozl_node_nodata(ZL_Compressor *c, uint32_t width,
                                      geozl_nodata_mode mode,
                                      uint64_t valueBits, int dtype,
                                      double radius);

// Compress a tile with a chain of codecs (geozl/chain.h). For example,
//
//   const geozl_codec chain[] = {{.kind = GEOZL_CODEC_PLANAR, .axis = -2},
//                                {.kind = GEOZL_OPENZL_ZIGZAG},
//                                {.kind = GEOZL_CODEC_PFOR}};
//   const size_t shape[] = {rows, columns};
//   geozl_2d_compress_c(chain, 3, GEOZL_DT_U16, shape, 2, tile, ...);
//
// predicts each row from the one above. src holds the ndim axes of shape in C
// order, the last one contiguous, aligned to the samples. It may be NULL only
// for an empty tile. One chain serves tiles of different shapes, because each
// call takes the geometry, the grid of a quantizer and the holes from its tile.
// Under a quantizer NaN goes in a mask and comes back as NaN, and an infinity
// that NODATA does not mark is refused.
//
// coeffs is a blob from geozl_coeffs_pack for the frame header, or NULL with a
// size of 0. Returns 0 on success; otherwise a ZL_ErrorCode with a one-line
// message in errCtx and *outSize set to 0.
GEOZL_API int geozl_2d_compress_c(const geozl_codec *chain, size_t length,
                                  int dtype, const size_t *shape, size_t ndim,
                                  const void *src, const void *coeffs,
                                  size_t coeffsSize, void *dst,
                                  size_t dstCapacity, size_t *outSize,
                                  char *errCtx, size_t errCtxSize);

// Write the decompressed byte size to outSize and return 0, so an empty frame
// reports a size of 0. An unreadable frame returns a ZL_ErrorCode and sets
// outSize to 0.
GEOZL_API int geozl_2d_frame_dsize_c(const void *frame, size_t frameSize,
                                     size_t *outSize);

// Upper bound on the frame any compress call writes for srcSize input bytes and
// a coefficient blob of coeffsSize bytes, 0 without one. A dstCapacity of this
// size never fails for lack of room. Returns 0 when the bound overflows size_t.
GEOZL_API size_t geozl_2d_compress_bound_c(size_t srcSize, size_t coeffsSize);

// Decompress a frame into dst. Set verify to 0 to skip checksum verification.
// dst must be aligned to the frame's element width, which the frame header does
// not record, so the call cannot check it; 8 bytes always suffices.
// Returns 0 on success; otherwise a ZL_ErrorCode with a one-line message in
// errCtx and *outSize set to 0.
// Safe across threads. After decoding a tile of up to 16 MiB, this call
// keeps its decompression context for later calls, unless the context holds
// more than 128 MiB. It keeps at most 64, each using a few times the size of
// its recent tiles. They are freed when the library unloads, except on
// Windows.
GEOZL_API int geozl_2d_decompress_c(const void *frame, size_t frameSize,
                                    void *dst, size_t dstCapacity,
                                    size_t *outSize, int verify, char *errCtx,
                                    size_t errCtxSize);

// Time reps round trips of a tile and return the best of each, in seconds, with
// the frame size in compSize. The arguments of the tile are as in
// geozl_2d_compress_c, and encoding includes building the graph. checksum
// controls frame checksums; verify controls verification during decode. Returns
// the first error.
GEOZL_API int geozl_2d_bench_c(const geozl_codec *chain, size_t length,
                               int dtype, const size_t *shape, size_t ndim,
                               const void *src, size_t reps, int checksum,
                               int verify, size_t *compSize, double *encSec,
                               double *decSec, char *errCtx, size_t errCtxSize);

// Copy a frame's coefficient blob without decompressing the payload. Return 0
// on success, -1 when absent, or a positive ZL_ErrorCode on failure. A frame
// older than OpenZL format GEOZL_COEFFS_FORMAT_MIN fails with
// ZL_ErrorCode_formatVersion_unsupported. Call with dst NULL to query the size.
GEOZL_API int geozl_2d_frame_coeffs_c(const void *frame, size_t frameSize,
                                      void *dst, size_t dstCapacity,
                                      size_t *outSize);

#if defined(__cplusplus)
}
#endif

#endif // GEOZL_H
