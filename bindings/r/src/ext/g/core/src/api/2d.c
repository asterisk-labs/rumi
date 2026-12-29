#define _POSIX_C_SOURCE 200809L // clock_gettime

#include "geozl/coeffs.h"
#include "geozl/geozl.h"

#include "openzl/zl_compress.h"
#include "openzl/zl_compressor.h"
#include "openzl/zl_data.h"
#include "openzl/zl_decompress.h"
#include "openzl/zl_errors_types.h"

#include "chain_graph.h"
#include "common/fail.h" // geozl_fail
#include "dctx_pool.h"
#include "openzl_error.h"

#include <float.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> // QueryPerformanceCounter
#endif

// The OpenZL 0.3 frame format.
#define GEOZL_FORMAT_VERSION 27

static int is_blank(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

// Append n bytes of s at *len with every run of blanks as one space.
static void append(char *dst, size_t cap, size_t *len, const char *s,
                   size_t n) {
  for (size_t i = 0; i < n && *len + 1 < cap; ++i) {
    if (!is_blank(s[i]))
      dst[(*len)++] = s[i];
    else if (*len != 0 && dst[*len - 1] != ' ')
      dst[(*len)++] = ' ';
  }
  dst[*len] = '\0';
}

static int skip(const char **s, const char *end, const char *prefix) {
  const size_t n = strlen(prefix);
  if ((size_t)(end - *s) < n || memcmp(*s, prefix, n) != 0)
    return 0;
  *s += n;
  return 1;
}

// Drop tail from the end of [s, *end) with the blanks and colons before it.
static void cut_tail(const char *s, const char **end, const char *tail) {
  const size_t n = strlen(tail);
  if ((size_t)(*end - s) < n || memcmp(*end - n, tail, n) != 0)
    return;
  *end -= n;
  while (*end > s && (is_blank((*end)[-1]) || (*end)[-1] == ':'))
    --*end;
}

static int contains(const char *s, const char *end, const char *needle,
                    size_t n) {
  for (; (size_t)(end - s) >= n; ++s)
    if (memcmp(s, needle, n) == 0)
      return 1;
  return 0;
}

// OpenZL's context string is a "Code:" line and a "Message:" that may span
// lines, then optional graph, node and transform lines and a stack trace with
// build paths (common/errors.c). Keep the code, the message when it says
// something and the node name, on one line.
void geozl_openzl_error(char *dst, size_t cap, ZL_Report r, const char *ctx) {
  static const char *const fields[] = {"\nGraph ID: ", "\nNode name: ",
                                       "\nNode ID: ", "\nTransform ID: ",
                                       "\nStack Trace:"};
  if (dst == NULL || cap == 0)
    return;
  const char *code = ZL_ErrorCode_toString(ZL_errorCode(r));
  size_t len = 0;
  dst[0] = '\0';
  append(dst, cap, &len, code, strlen(code));
  // Any other text says the error belongs to another context.
  const char *msg = ctx != NULL && strncmp(ctx, "Code: ", 6) == 0
                        ? strstr(ctx, "\nMessage: ")
                        : NULL;
  if (msg == NULL)
    return;
  msg += strlen("\nMessage: ");
  const char *end = msg + strlen(msg);
  for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
    const char *f = strstr(msg, fields[i]);
    if (f != NULL && f < end)
      end = f;
  }
  const char *node = strstr(end, "\nNode name: ");

  // OpenZL labels an error as it travels up, and a converted static error
  // repeats the code ahead of its format string.
  int format = 0;
  for (;;) {
    while (msg < end && is_blank(*msg))
      ++msg;
    const char *at = msg;
    if (skip(&msg, end, "Converting static error:")) {
      format = 1;
      continue;
    }
    if (skip(&msg, end, "Attaching to pre-existing error:") ||
        skip(&msg, end, "Forwarding error:") ||
        skip(&msg, end, "Unconditional failure:"))
      continue;
    if (skip(&msg, end, code) && msg < end && *msg == ':') {
      ++msg;
      continue;
    }
    msg = at;
    break;
  }
  while (end > msg && is_blank(end[-1]))
    --end;
  // The format string is unexpanded, mostly "...: <code>: %s" with nothing for
  // the %s.
  if (format) {
    cut_tail(msg, &end, "%s");
    cut_tail(msg, &end, code);
    if (end > msg && memchr(msg, '%', (size_t)(end - msg)) != NULL)
      end = msg;
  }
  // snprintf spells a missing message "(null)".
  if (end - msg == 6 && memcmp(msg, "(null)", 6) == 0)
    end = msg;
  if (msg < end) {
    append(dst, cap, &len, ": ", 2);
    append(dst, cap, &len, msg, (size_t)(end - msg));
  }
  if (node != NULL) {
    node += strlen("\nNode name: ");
    const size_t n = strcspn(node, "\n");
    if (n != 0 && !contains(msg, end, node, n)) {
      append(dst, cap, &len, " (node ", 7);
      append(dst, cap, &len, node, n);
      append(dst, cap, &len, ")", 1);
    }
  }
}

// The alignment OpenZL wants for a numeric buffer of this width.
static size_t numeric_align(size_t eltWidth) {
  switch (eltWidth) {
  case 2:  return _Alignof(uint16_t);
  case 4:  return _Alignof(uint32_t);
  case 8:  return _Alignof(uint64_t);
  default: return 1;
  }
}

// OpenZL reads src even for an empty stream, so a NULL one points here. A
// uint64_t is aligned for every element width.
static const uint64_t empty_src = 0;

// Refuse a tile that OpenZL would dereference, overflow or fail to wrap.
static int tile_refused(geozl_tile *tile, char *err, size_t errSize) {
  if (!GEOZL_DT_OK(tile->dtype))
    return geozl_fail(err, errSize,
                      "dtype %d is outside the geozl_dtype codes, which run 0 "
                      "to %d",
                      tile->dtype, (int)GEOZL_DT_F64);
  if (tile->shape == NULL && tile->ndim != 0)
    return geozl_fail(err, errSize, "shape is NULL but ndim is %zu",
                      tile->ndim);
  const size_t width = geozl_dtype_width(tile->dtype);
  tile->numElts = 1;
  for (size_t i = 0; i < tile->ndim; ++i)
    if (tile->shape[i] == 0)
      tile->numElts = 0;
  for (size_t i = 0; i < tile->ndim && tile->numElts != 0; ++i) {
    if (tile->shape[i] > SIZE_MAX / width / tile->numElts)
      return geozl_fail(err, errSize, "the bytes of the tile overflow size_t");
    tile->numElts *= tile->shape[i];
  }
  if (tile->src == NULL && tile->numElts != 0)
    return geozl_fail(err, errSize, "src is NULL but the tile has %zu samples",
                      tile->numElts);
  if (tile->src == NULL)
    tile->src = &empty_src;
  // ZL_TypedRef_createNumeric returns NULL for a misaligned buffer, which reads
  // as an allocation failure, and a quantizer reads src before that.
  if ((uintptr_t)tile->src % numeric_align(width) != 0)
    return geozl_fail(err, errSize,
                      "src is not aligned to its %zu-byte samples", width);
  return 0;
}

static int coeffs_refused(const void *coeffs, size_t coeffsSize, char *err,
                          size_t errSize) {
  if (coeffs == NULL && coeffsSize == 0)
    return 0;
  if (coeffs == NULL || coeffsSize == 0 ||
      geozl_coeffs_parse(coeffs, coeffsSize, NULL, 0, NULL, 0, NULL, NULL) != 0)
    return geozl_fail(err, errSize, "coefficients are not a valid blob");
  return 0;
}

// Some codecs of OpenZL refuse a tile by its values, and only when they get to
// them. OpenZL quotes its own code there, so say it as the rest of the chain.
static int values_refused(const geozl_codec *chain, size_t length,
                          const char *ctx, char *err, size_t errSize) {
  if (ctx == NULL)
    return 0;
  if (strstr(ctx, "zl.divide_by") != NULL)
    return geozl_fail(err, errSize,
                      "DivideBy has a divisor that does not divide every "
                      "sample, read as an unsigned number");
  if (strstr(ctx, "zl.private.constant") != NULL)
    return geozl_fail(err, errSize,
                      "Constant takes samples that are all the same");
  // After RangePack and TokenizeNumeric the width depends on the tile.
  if (strstr(ctx, "eltWidth != 2") != NULL)
    return geozl_fail(err, errSize,
                      "%s takes samples of 1 or 2 bytes, and this tile leaves "
                      "wider ones. Put TransposeSplit before it",
                      geozl_codec_name(chain[length - 1].kind));
  return 0;
}

// OpenZL keeps the size of each part of a frame in 32 bits, and drops the rest
// of a larger one without an error. The frame then says that it is shorter.
static int size_lost(const void *frame, size_t size) {
  if (size <= UINT32_MAX)
    return 0;
  const ZL_Report said = ZL_getCompressedSize(frame, size);
  return ZL_isError(said) || ZL_validResult(said) != size;
}

static ZL_Report disable(ZL_CCtx *cctx, ZL_CParam param) {
  return ZL_CCtx_setParameter(cctx, param, ZL_TernaryParam_disable);
}

// Compress a tile that the checks above took. The graph is built for this tile
// alone, because its grid and its masks depend on the samples.
static int compress_tile(const geozl_codec *chain, size_t length,
                         const geozl_tile *tile, const void *coeffs,
                         size_t coeffsSize, int checksum, void *dst,
                         size_t dstCapacity, size_t *outSize, char *err,
                         size_t errSize) {
  ZL_Compressor *c = ZL_Compressor_create();
  ZL_CCtx *cctx = ZL_CCtx_create();
  ZL_TypedRef *in = ZL_TypedRef_createNumeric(
      tile->src, geozl_dtype_width(tile->dtype), tile->numElts);
  ZL_Report r;
  if (c == NULL || cctx == NULL || in == NULL) {
    geozl_fail(err, errSize, "out of memory for the compression context");
    r = ZL_returnError(ZL_ErrorCode_allocation);
    goto done;
  }

  const ZL_GraphID graph =
      geozl_chain_graph(c, chain, length, tile, err, errSize);
  if (!ZL_GraphID_isValid(graph)) {
    if (err != NULL && errSize != 0 && err[0] == '\0')
      geozl_fail(err, errSize,
                 "OpenZL could not build the graph of this chain");
    r = ZL_returnError(ZL_ErrorCode_graph_invalid);
    goto done;
  }
  r = ZL_Compressor_selectStartingGraphID(c, graph);
  if (ZL_isError(r)) {
    geozl_openzl_error(err, errSize, r,
                       ZL_Compressor_getErrorContextString(c, r));
    goto done;
  }

  // refCompressor resets any parameter already set, so it goes first.
  r = ZL_CCtx_refCompressor(cctx, c);
  if (!ZL_isError(r))
    r = ZL_CCtx_setParameter(cctx, ZL_CParam_formatVersion,
                             GEOZL_FORMAT_VERSION);
  if (!ZL_isError(r) && (!checksum || geozl_chain_is_lossy(chain, length)))
    r = disable(cctx, ZL_CParam_contentChecksum);
  if (!ZL_isError(r) && !checksum)
    r = disable(cctx, ZL_CParam_compressedChecksum);
  if (!ZL_isError(r) && coeffs != NULL)
    r = ZL_CCtx_addHeaderComment(cctx, coeffs, coeffsSize);
  if (!ZL_isError(r))
    r = ZL_CCtx_compressTypedRef(cctx, dst, dstCapacity, in);
  if (ZL_isError(r)) {
    const char *ctx = ZL_CCtx_getErrorContextString(cctx, r);
    if (ZL_errorCode(r) == ZL_ErrorCode_node_invalid_input &&
        values_refused(chain, length, ctx, err, errSize))
      r = ZL_returnError(ZL_ErrorCode_graph_invalid);
    else
      geozl_openzl_error(err, errSize, r, ctx);
  } else if (size_lost(dst, ZL_validResult(r))) {
    geozl_fail(err, errSize,
               "a part of the frame takes 4 GiB, and OpenZL cannot store its "
               "size. Cut the tile into smaller ones");
    r = ZL_returnError(ZL_ErrorCode_temporaryLibraryLimitation);
  } else if (outSize != NULL) {
    *outSize = ZL_validResult(r);
  }

done:
  ZL_TypedRef_free(in);
  ZL_CCtx_free(cctx);
  ZL_Compressor_free(c);
  return ZL_isError(r) ? (int)ZL_errorCode(r) : 0;
}

GEOZL_API int geozl_2d_compress_c(const geozl_codec *chain, size_t length,
                                  int dtype, const size_t *shape, size_t ndim,
                                  const void *src, const void *coeffs,
                                  size_t coeffsSize, void *dst,
                                  size_t dstCapacity, size_t *outSize,
                                  char *errCtx, size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (outSize != NULL)
    *outSize = 0;
  geozl_tile tile = {.src = src, .dtype = dtype, .shape = shape, .ndim = ndim};
  if (geozl_2d_chain_check_c(chain, length, errCtx, errCtxSize) != 0 ||
      tile_refused(&tile, errCtx, errCtxSize) ||
      coeffs_refused(coeffs, coeffsSize, errCtx, errCtxSize))
    return (int)ZL_ErrorCode_parameter_invalid;
  if (dst == NULL && dstCapacity != 0) {
    geozl_fail(errCtx, errCtxSize, "dst is NULL but dstCapacity is %zu",
               dstCapacity);
    return (int)ZL_ErrorCode_parameter_invalid;
  }
  return compress_tile(chain, length, &tile, coeffs, coeffsSize, 1, dst,
                       dstCapacity, outSize, errCtx, errCtxSize);
}

GEOZL_API int geozl_2d_frame_coeffs_c(const void *frame, size_t frameSize,
                                      void *dst, size_t dstCapacity,
                                      size_t *outSize) {
  if (outSize != NULL)
    *outSize = 0;
  if (frame == NULL && frameSize != 0)
    return (int)ZL_ErrorCode_parameter_invalid;
  ZL_FrameInfo *fi = ZL_FrameInfo_create(frame, frameSize);
  if (fi == NULL)
    return (int)ZL_ErrorCode_corruption;

  // A frame older than the header comment cannot carry coefficients, and
  // GeoZL reads only current frames, so it is refused by its own code.
  ZL_Report fv = ZL_FrameInfo_getFormatVersion(fi);
  if (ZL_isError(fv) || ZL_validResult(fv) < GEOZL_COEFFS_FORMAT_MIN) {
    ZL_FrameInfo_free(fi);
    return ZL_isError(fv) ? (int)ZL_errorCode(fv)
                          : (int)ZL_ErrorCode_formatVersion_unsupported;
  }

  ZL_RESULT_OF(ZL_Comment) cr = ZL_FrameInfo_getComment(fi);
  int rc;
  if (ZL_RES_isError(cr)) {
    rc = (int)ZL_RES_code(cr);
  } else {
    ZL_Comment cm = ZL_RES_value(cr);
    int parsed = cm.size == 0
                     ? 1
                     : geozl_coeffs_parse(cm.data, cm.size, NULL, 0, NULL, 0,
                                          NULL, NULL);
    if (parsed == 1) {
      rc = -1;
    } else if (parsed != 0) {
      rc = (int)ZL_ErrorCode_corruption;
    } else if (outSize != NULL && dst == NULL) {
      *outSize = cm.size;
      rc = 0;
    } else if (dst == NULL || dstCapacity < cm.size) {
      rc = (int)ZL_ErrorCode_dstCapacity_tooSmall;
    } else {
      memcpy(dst, cm.data, cm.size);
      if (outSize != NULL)
        *outSize = cm.size;
      rc = 0;
    }
  }
  ZL_FrameInfo_free(fi);
  return rc;
}

GEOZL_API int geozl_2d_frame_dsize_c(const void *frame, size_t frameSize,
                                     size_t *outSize) {
  if (outSize != NULL)
    *outSize = 0;
  if (frame == NULL && frameSize != 0)
    return (int)ZL_ErrorCode_parameter_invalid;
  ZL_Report r = ZL_getDecompressedSize(frame, frameSize);
  if (ZL_isError(r))
    return (int)ZL_errorCode(r);
  if (outSize != NULL)
    *outSize = ZL_validResult(r);
  return 0;
}

// OpenZL bounds a frame by its input when store on expansion is on, which
// GeoZL never turns off. The frame header grows by the comment and its length,
// which OpenZL budgets as 4 bytes.
GEOZL_API size_t geozl_2d_compress_bound_c(size_t srcSize, size_t coeffsSize) {
  if (srcSize > SIZE_MAX / 4 || coeffsSize > SIZE_MAX / 4)
    return 0;
  return ZL_compressBound(srcSize) + (coeffsSize == 0 ? 0 : 4 + coeffsSize);
}

static ZL_Report decoder_open(ZL_DCtx **out, char *errCtx, size_t errCtxSize) {
  *out = geozl_dctx_take();
  if (*out != NULL)
    return ZL_returnSuccess();
  ZL_DCtx *dctx = ZL_DCtx_create();
  if (dctx == NULL) {
    geozl_fail(errCtx, errCtxSize,
               "out of memory for the decompression context");
    return ZL_returnError(ZL_ErrorCode_allocation);
  }
  ZL_Report r = geozl_register_decoders(dctx);
  if (ZL_isError(r)) {
    geozl_openzl_error(errCtx, errCtxSize, r,
                       ZL_DCtx_getErrorContextString(dctx, r));
    ZL_DCtx_free(dctx);
    return r;
  }
  *out = dctx;
  return r;
}

// verify == 0 skips checksum verification.
static ZL_Report decoder_run(ZL_DCtx *dctx, int verify, const void *frame,
                             size_t frameSize, void *dst, size_t dstCapacity,
                             size_t *decodedSize, char *errCtx,
                             size_t errCtxSize) {
  ZL_Report r = ZL_returnSuccess();
  if (!verify) {
    // OpenZL resets both checksum settings after each decoded frame.
    r = ZL_DCtx_setParameter(dctx, ZL_DParam_checkCompressedChecksum,
                             ZL_TernaryParam_disable);
    if (!ZL_isError(r))
      r = ZL_DCtx_setParameter(dctx, ZL_DParam_checkContentChecksum,
                               ZL_TernaryParam_disable);
  }
  // Our frames carry a single numeric output; ZL_DCtx_decompress only returns
  // serial, so the typed variant is required. dst must be aligned to the
  // element width.
  ZL_OutputInfo info;
  if (!ZL_isError(r))
    r = ZL_DCtx_decompressTyped(dctx, &info, dst, dstCapacity, frame,
                                frameSize);
  if (ZL_isError(r))
    geozl_openzl_error(errCtx, errCtxSize, r,
                       ZL_DCtx_getErrorContextString(dctx, r));
  else
    *decodedSize = (size_t)info.decompressedByteSize;
  return r;
}

GEOZL_API int geozl_2d_decompress_c(const void *frame, size_t frameSize,
                                    void *dst, size_t dstCapacity,
                                    size_t *outSize, int verify, char *errCtx,
                                    size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  if (outSize != NULL)
    *outSize = 0;
  if (frame == NULL && frameSize != 0) {
    geozl_fail(errCtx, errCtxSize, "frame is NULL but frameSize is %zu",
               frameSize);
    return (int)ZL_ErrorCode_parameter_invalid;
  }
  if (dst == NULL && dstCapacity != 0) {
    geozl_fail(errCtx, errCtxSize, "dst is NULL but dstCapacity is %zu",
               dstCapacity);
    return (int)ZL_ErrorCode_parameter_invalid;
  }
  // OpenZL decodes into a buffer of its own for a NULL dst and then drops it,
  // so a frame with samples would report success.
  uint64_t none;
  if (dst == NULL)
    dst = &none;

  ZL_DCtx *dctx;
  ZL_Report r = decoder_open(&dctx, errCtx, errCtxSize);
  if (ZL_isError(r))
    return (int)ZL_errorCode(r);
  size_t decodedSize = 0;
  r = decoder_run(dctx, verify, frame, frameSize, dst, dstCapacity,
                  &decodedSize, errCtx, errCtxSize);
  if (ZL_isError(r)) {
    ZL_DCtx_free(dctx);
    return (int)ZL_errorCode(r);
  }
  geozl_dctx_give(dctx, decodedSize);
  if (outSize != NULL)
    *outSize = decodedSize;
  return 0;
}

#ifdef _WIN32
// The Windows C runtime has no clock_gettime.
static double now_sec(void) {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart / (double)f.QuadPart;
}
#else
static double now_sec(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
#endif

// Fall back to the run mean when one repetition is below clock resolution.
static double best_or_mean(double best, double run, size_t reps) {
  return best > 0.0 ? best : run / (double)reps;
}

GEOZL_API int geozl_2d_bench_c(const geozl_codec *chain, size_t length,
                               int dtype, const size_t *shape, size_t ndim,
                               const void *src, size_t reps, int checksum,
                               int verify, size_t *compSize, double *encSec,
                               double *decSec, char *errCtx,
                               size_t errCtxSize) {
  if (errCtx != NULL && errCtxSize != 0)
    errCtx[0] = '\0';
  geozl_tile tile = {.src = src, .dtype = dtype, .shape = shape, .ndim = ndim};
  if (geozl_2d_chain_check_c(chain, length, errCtx, errCtxSize) != 0 ||
      tile_refused(&tile, errCtx, errCtxSize))
    return (int)ZL_ErrorCode_parameter_invalid;
  if (reps == 0) {
    geozl_fail(errCtx, errCtxSize, "reps is 0, there is nothing to time");
    return (int)ZL_ErrorCode_parameter_invalid;
  }

  ZL_DCtx *dctx;
  ZL_Report r = decoder_open(&dctx, errCtx, errCtxSize);
  if (ZL_isError(r))
    return (int)ZL_errorCode(r);

  const size_t tileBytes = tile.numElts * geozl_dtype_width(dtype);
  const size_t cap = geozl_2d_compress_bound_c(tileBytes, 0);
  void *cbuf = cap == 0 ? NULL : malloc(cap);
  void *dbuf = NULL;
  double bestEnc = DBL_MAX;
  double bestDec = DBL_MAX;
  double runEnc = 0.0;
  double runDec = 0.0;
  double mark;
  size_t sz = 0;
  size_t dsize;
  size_t decodedSize = 0;
  int rc = 0;

  if (cbuf == NULL) {
    if (cap == 0)
      geozl_fail(errCtx, errCtxSize,
                 "a tile of %zu bytes has no frame size bound", tileBytes);
    else
      geozl_fail(errCtx, errCtxSize, "out of memory for a %zu-byte frame", cap);
    rc = (int)ZL_ErrorCode_allocation;
    goto done;
  }

  mark = now_sec();
  for (size_t i = 0; i < reps; ++i) {
    double t0 = now_sec();
    rc = compress_tile(chain, length, &tile, NULL, 0, checksum, cbuf, cap, &sz,
                       errCtx, errCtxSize);
    double dt = now_sec() - t0;
    if (rc != 0)
      goto done;
    if (dt < bestEnc)
      bestEnc = dt;
  }
  runEnc = now_sec() - mark;

  rc = geozl_2d_frame_dsize_c(cbuf, sz, &dsize);
  if (rc != 0) {
    geozl_fail(errCtx, errCtxSize,
               "the frame just written has no readable size: %s",
               ZL_ErrorCode_toString((ZL_ErrorCode)rc));
    goto done;
  }
  dbuf = malloc(dsize ? dsize : 1); // malloc is max-aligned, fine for numeric
  if (dbuf == NULL) {
    geozl_fail(errCtx, errCtxSize, "out of memory for %zu decoded bytes",
               dsize);
    rc = (int)ZL_ErrorCode_allocation;
    goto done;
  }

  mark = now_sec();
  for (size_t i = 0; i < reps; ++i) {
    double t0 = now_sec();
    r = decoder_run(dctx, verify, cbuf, sz, dbuf, dsize, &decodedSize, errCtx,
                    errCtxSize);
    double dt = now_sec() - t0;
    if (ZL_isError(r)) {
      rc = (int)ZL_errorCode(r);
      goto done;
    }
    if (dt < bestDec)
      bestDec = dt;
  }
  runDec = now_sec() - mark;

  if (compSize != NULL)
    *compSize = sz;
  if (encSec != NULL)
    *encSec = best_or_mean(bestEnc, runEnc, reps);
  if (decSec != NULL)
    *decSec = best_or_mean(bestDec, runDec, reps);

done:
  free(dbuf);
  free(cbuf);
  if (rc == 0)
    geozl_dctx_give(dctx, decodedSize);
  else
    ZL_DCtx_free(dctx);
  return rc;
}
