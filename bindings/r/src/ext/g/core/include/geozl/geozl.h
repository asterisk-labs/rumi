#ifndef GEOZL_H
#define GEOZL_H

#include "geozl/coeffs.h"
#include "geozl/ctids.h"
#include "geozl/dtype.h"
#include "geozl/export.h"
#include "geozl/quant_linear_params.h"
#include "geozl/quant_log_params.h"
#include "geozl/quant_sqrt_params.h"
#include "geozl/version.h"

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
GEOZL_API ZL_NodeID geozl_node_planar_zigzag(ZL_Compressor *c, uint32_t width,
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
GEOZL_API ZL_NodeID geozl_node_med_zigzag(ZL_Compressor *c, uint32_t width,
                                          uint32_t planes);
GEOZL_API ZL_NodeID geozl_node_average(ZL_Compressor *c, uint32_t width,
                                       uint32_t planes);
GEOZL_API ZL_NodeID geozl_node_wp_static(ZL_Compressor *c, uint32_t width,
                                         uint32_t planes);
GEOZL_API ZL_NodeID geozl_node_deinterleave(ZL_Compressor *c);
GEOZL_API ZL_NodeID geozl_node_pfor(ZL_Compressor *c);
// Build a quantizer node from resolved parameters, the fields a frame header
// carries. geozl_node_quant resolves them from a recipe.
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

// Build a quantizer node from an error recipe, as geozl_2d_graph_open_c does.
// error takes the LINEAR, LOG and SQRT recipes geozl_2d_compress_c lists. src
// holds numElts samples of dtype and fixes the grid. A SQRT recipe without A
// and B fits them from src read as rows of width samples, and width is unused
// otherwise. nodataMode and nodataBits are as in geozl_2d_compress_c, and a
// VALUE sentinel stays out of the fit and the grid. The node does not fill
// holes; put geozl_node_nodata in front of it. The node does not check later
// tiles against src, so compress only tiles inside its domain, with
// ZL_CParam_contentChecksum disabled because the decoded samples differ from
// the input. Returns ZL_NODE_ILLEGAL on failure, including a lossless recipe,
// with details in errCtx.
GEOZL_API ZL_NodeID geozl_node_quant(ZL_Compressor *c, const char *error,
                                     uint32_t width, int dtype, int nodataMode,
                                     uint64_t nodataBits, const void *src,
                                     size_t numElts, char *errCtx,
                                     size_t errCtxSize);

// Missing-data handling. NAN applies to floating-point data; VALUE uses the
// caller-provided sentinel bits. The geozl_2d_* calls refuse NAN with an
// integer dtype and VALUE with a dtype whose width is not eltWidth.
typedef enum {
  GEOZL_NODATA_NONE = 0,
  GEOZL_NODATA_NAN = 1,
  GEOZL_NODATA_VALUE = 2
} geozl_nodata_mode;

// Build a nodata node. Sentinel mode uses dtype to guard values that lossy
// stages may move onto valueBits. radius is their maximum error; use 0 for a
// lossless path and INFINITY when it is unknown. In NaN mode a radius of 0
// keeps every NaN's bits, and any other marks every NaN as a hole.
GEOZL_API ZL_NodeID geozl_node_nodata(ZL_Compressor *c, uint32_t width,
                                      geozl_nodata_mode mode,
                                      uint64_t valueBits, int dtype,
                                      double radius);

// Compress a raster with a graph recipe such as
// "planar>zigzag>transpose>entropy". error accepts:
//
//   NULL or ""                 lossless
//   "LINEAR:MAX_ERROR=V"       |x - x^| <= V
//   "LOG:MAX_ERROR=P%"         |x - x^| <= (P/100) * |x|
//   "SQRT:MAX_ERROR=VN"        |x - x^| <= V * sqrt(a + b*x)
//
// A SQRT recipe without A and B fits src. Supply both values to reuse one grid
// across tiles. nodataBits contains the sentinel's low eltWidth bytes and is
// read only for GEOZL_NODATA_VALUE. src must be aligned to eltWidth and may be
// NULL only when numElts is 0. Returns 0 on success; otherwise a ZL_ErrorCode
// with a one-line message in errCtx and *outSize set to 0.
GEOZL_API int geozl_2d_compress_c(const char *method, uint32_t width,
                                  uint32_t planes,
                                  const char *error, int dtype, int nodataMode,
                                  uint64_t nodataBits, const void *src,
                                  size_t numElts, size_t eltWidth, void *dst,
                                  size_t dstCapacity, size_t *outSize,
                                  char *errCtx, size_t errCtxSize);

// Reusable graph for tiles with the same configuration. src fixes the lossy
// grid, and a later tile the grid cannot hold to its bound is refused before
// compression. That is a negative sample when src had none, a floating-point
// sample whose magnitude exceeds src's largest magnitude under LINEAR, or a
// value outside src's range under SQRT. Integer LINEAR and every LOG grid span
// the whole dtype. A graph serves one call at a time; distinct graphs are
// independent.
typedef struct geozl_2d_graph_s geozl_2d_graph;

// *out is NULL after a failure. src must be aligned to eltWidth and may be NULL
// only when numElts is 0.
GEOZL_API int geozl_2d_graph_open_c(geozl_2d_graph **out, const char *method,
                                    uint32_t width, uint32_t planes,
                                    const char *error,
                                    int dtype, int nodataMode,
                                    uint64_t nodataBits, const void *src,
                                    size_t numElts, size_t eltWidth,
                                    char *errCtx, size_t errCtxSize);

// Compress one tile with an open graph. The element width comes from the graph.
// A declared nodata value is excluded from the lossy domain check. A predictor
// that reads rows refuses a tile longer than one row that is not whole rows of
// the graph's width. src must be aligned to the element width and may be NULL
// only when numElts is 0, and *outSize is 0 after a failure.
GEOZL_API int geozl_2d_compress_graph_c(geozl_2d_graph *g, const void *src,
                                        size_t numElts, void *dst,
                                        size_t dstCapacity, size_t *outSize,
                                        char *errCtx, size_t errCtxSize);

// Free a graph. Accepts NULL.
GEOZL_API void geozl_2d_graph_close_c(geozl_2d_graph *g);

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
GEOZL_API int geozl_2d_decompress_c(const void *frame, size_t frameSize,
                                    void *dst, size_t dstCapacity,
                                    size_t *outSize, int verify, char *errCtx,
                                    size_t errCtxSize);

// Benchmark one graph for reps round trips. checksum controls frame checksums;
// verify controls verification during decode. src must be aligned to eltWidth
// and may be NULL only when numElts is 0. Returns the first error.
GEOZL_API int geozl_2d_bench_c(const char *method, uint32_t width,
                               uint32_t planes,
                               const char *error, int dtype, int nodataMode,
                               uint64_t nodataBits, const void *src,
                               size_t numElts, size_t eltWidth, size_t reps,
                               int checksum, int verify, size_t *compSize,
                               double *encSec, double *decSec, char *errCtx,
                               size_t errCtxSize);

// Compress one tile and attach a blob produced by geozl_coeffs_pack. Passing
// NULL and zero writes an unannotated frame. Coefficients apply to one call and
// do not become part of the graph. Otherwise as geozl_2d_compress_graph_c.
GEOZL_API int geozl_2d_compress_coeffs_c(geozl_2d_graph *g, const void *src,
                                         size_t numElts, const void *coeffs,
                                         size_t coeffsSize, void *dst,
                                         size_t dstCapacity, size_t *outSize,
                                         char *errCtx, size_t errCtxSize);

// Copy a frame's coefficient blob without decompressing the payload. Return 0
// on success, -1 when absent, or a positive ZL_ErrorCode on failure. A frame
// older than OpenZL format GEOZL_COEFFS_FORMAT_MIN fails with
// ZL_ErrorCode_formatVersion_unsupported. Call with dst NULL to query the size.
GEOZL_API int geozl_2d_frame_coeffs_c(const void *frame, size_t frameSize,
                                      void *dst, size_t dstCapacity,
                                      size_t *outSize);

// A slot of this many bytes holds any recipe name geozl_2d_grid_c writes.
#define GEOZL_2D_NAME_MAX 48

// Expand a profiler prior into recipe names, one per stride-byte slot. prior is
// a predictor name, "none" or "id" for the no-predictor path, or NULL or "" for
// every predictor. Returns -1 for an unknown prior, or for a stride below
// GEOZL_2D_NAME_MAX or NULL names when maxNames is nonzero, and otherwise
// writes the number of names to outCount.
GEOZL_API int geozl_2d_grid_c(const char *prior, size_t eltWidth, char *names,
                              size_t stride, size_t maxNames, size_t *outCount);

#if defined(__cplusplus)
}
#endif

#endif // GEOZL_H
