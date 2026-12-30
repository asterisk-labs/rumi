#ifndef RUMI_H
#define RUMI_H

#include <stddef.h>
#include <stdint.h>

#include "dlpack/dlpack.h"

#ifdef __cplusplus
extern "C" {
#endif

// Export only the public C ABI when symbol visibility is hidden.
#if defined(_WIN32)
#  if defined(RUMI_STATIC)
#    define RUMI_API
#  elif defined(RUMI_BUILD)
#    define RUMI_API __declspec(dllexport)
#  else
#    define RUMI_API __declspec(dllimport)
#  endif
#elif defined(RUMI_BUILD)
#  define RUMI_API __attribute__((visibility("default")))
#else
#  define RUMI_API
#endif


// Version.

// C API compatibility version.
#define RUMI_API_VERSION 1

RUMI_API int         rumi_api_version(void);
RUMI_API const char* rumi_version_string(void);

// Maximum OpenZL frame format version accepted by the linked decoder.
RUMI_API int         rumi_openzl_format_version(void);


// Status.

typedef enum {
    RUMI_OK              = 0,
    RUMI_ERR_INVALID     = 1,
    RUMI_ERR_IO          = 2,
    RUMI_ERR_PARSE       = 3,
    RUMI_ERR_FORMAT      = 4,
    RUMI_ERR_DECODE      = 5,
    RUMI_ERR_OOM         = 6,
    RUMI_ERR_UNSUPPORTED = 7,
    RUMI_ERR_STATE       = 8,
    RUMI_ERR_INTERNAL    = 99
} rumi_status;

// Error from the last status-returning call on this thread, or NULL. The
// pointer stays valid until the next such call or rumi_clear_error.
RUMI_API const char* rumi_last_error(void);

RUMI_API void rumi_clear_error(void);


// Memory.

// Release a buffer returned by rumi_plan_ranges, rumi_geozl_compress,
// rumi_write, or rumi_geokeys. Other pointers remain caller-owned.
RUMI_API void rumi_free(void* ptr);


// Resource limits.

// Process-wide safety limit for decoded frames and other input-sized
// allocations. Passing 0 restores the one-gibibyte default. Both functions
// return the effective limit.
RUMI_API uint64_t rumi_set_max_frame_bytes(uint64_t n);
RUMI_API uint64_t rumi_get_max_frame_bytes(void);

// Threads.

// Process-wide read thread count in 1..1024. RUMI_NUM_THREADS may be an integer
// in that range or ALL_CPUS; any other value is an error. The first parallel
// read fixes the pool size; changing it later returns RUMI_ERR_STATE. A forked
// child starts with its own setting.
RUMI_API rumi_status rumi_set_num_threads(int n);
RUMI_API rumi_status rumi_get_num_threads(int* out);


// Checksums.

// Process-wide OpenZL checksum verification. RUMI_VERIFY accepts 0/1,
// false/true, off/on, or no/yes; any other value is an error. The first decoded
// frame pins the setting; changing it later returns RUMI_ERR_STATE. on must be
// 0 or 1.
RUMI_API rumi_status rumi_set_checksum_verification(int on);
RUMI_API rumi_status rumi_get_checksum_verification(int* out);


// Dtypes and external-header fields.

// Generated from rumi_dtypes.def. RUMI_DT_UNKNOWN = 0 has no row.
typedef enum {
    RUMI_DT_UNKNOWN = 0,
#define RUMI_DTYPE(code, sym, name, sf, bits, store, comp, dlcode, dlbits, lanes, numpy) \
    RUMI_DT_##sym = code,
#include "rumi_dtypes.def"
#undef RUMI_DTYPE
} rumi_dtype;

// bits describes the file encoding; storage_bytes describes one decoded
// sample. component_bytes is smaller only for complex samples that OpenZL may
// decode as a stream of components. numpy is NULL when NumPy has no exact
// scalar for the type.
typedef struct {
    uint8_t     code;
    uint8_t     sample_format;
    uint8_t     bits;
    uint8_t     storage_bytes;
    uint8_t     component_bytes;
    uint8_t     dl_code;
    uint8_t     dl_bits;
    uint16_t    dl_lanes;
    const char* name;
    const char* numpy;
} rumi_dtype_info;

// Return the native registry-row size.
RUMI_API size_t rumi_dtype_info_size(void);

// Return the process-lifetime registry length. If out is not NULL, it receives
// the registry. The caller does not own it.
RUMI_API size_t rumi_dtype_registry(const rumi_dtype_info** out);

// Parsed fields from an external header. dtype is the canonical rumi type;
// sample_format and bits_per_sample expose its on-disk encoding.
typedef struct {
    uint32_t image_width;
    uint32_t image_length;
    // Time steps. 1 is an Image, more is a Cube.
    uint32_t time_count;
    uint16_t tile_width;
    uint16_t tile_length;
    uint16_t samples_per_pixel;
    uint8_t  bits_per_sample;
    uint8_t  sample_format;
    // Entry in the frame_unit registry; resolve its axes with rumi_unit_name.
    uint8_t  frame_unit;
    uint32_t tiles_across;
    uint32_t tiles_down;
    uint64_t base_frame_offset;
    rumi_dtype dtype;
} rumi_header;


// Layout.

// The axes a result may carry, in canonical order, indexing rumi_layout.stride.
#define RUMI_OUT_N 0
#define RUMI_OUT_T 1
#define RUMI_OUT_B 2
#define RUMI_OUT_Y 3
#define RUMI_OUT_X 4
#define RUMI_OUT_NDIM 5

// shape[0..ndim) follows the pattern; grouped axes become one dimension. The
// remaining shape entries are zero. stride is indexed by RUMI_OUT_* and is
// measured in elements. native is non-zero when the axes are in n, t, b, y, x
// order, ignoring omitted axes.
typedef struct {
    int64_t shape[5];
    int     ndim;
    int64_t stride[5];
    int     native;
} rumi_layout;

// Return a static default pattern for a single or multi-item read. times is
// the file's time_count, not the number of selected steps.
RUMI_API const char* rumi_default_pattern(size_t n_items, uint32_t times);

// Compile a pattern for the selected n, t, b, y, x extents. Every extent must
// be positive, and an omitted axis must have extent one. NULL uses the default
// pattern. Strides are in elements.
RUMI_API rumi_status
rumi_compile_layout(const char*  pattern,
                    int64_t n, int64_t t, int64_t b, int64_t y, int64_t x,
                    rumi_layout* out);


// Frames.
//
// Helpers for cutting an array into frames without passing the array to C.

// Axis roles used by frame patterns. Y and X are full image axes; H and W are
// their tile-local parts after splitting.
typedef enum {
    RUMI_AXIS_BAND = 0,
    RUMI_AXIS_Y    = 1,
    RUMI_AXIS_X    = 2,
    RUMI_AXIS_H    = 3,
    RUMI_AXIS_W    = 4,
    RUMI_AXIS_TIME = 5
} rumi_axis;

#define RUMI_MAX_AXES 4

// input is the source-array axis order. frame is the decoded frame axis order.
// index lists band/time axes outside the frame, outermost first.
typedef struct {
    uint8_t input[RUMI_MAX_AXES];
    int     input_ndim;
    uint8_t frame[RUMI_MAX_AXES];
    int     frame_ndim;
    uint8_t index[2];
    int     index_ndim;
} rumi_frame_pattern;

// Compile a pattern such as "b (row h) (col w) -> row col (b h w)". Spatial
// splits use ceiling division, so edge frames may be smaller than tile_size.
RUMI_API rumi_status
rumi_compile_frame_pattern(const char* pattern, rumi_frame_pattern* out);

// Resolve a compiled pattern to the frame_unit for these band and time counts.
// Singleton band or time axes are removed here.
RUMI_API rumi_status
rumi_frame_unit(const rumi_frame_pattern* pattern, uint16_t bands,
                uint32_t times, uint8_t* out);

// Write the unit's frame axes, such as "b h w", as a NUL-terminated string.
// Eight bytes are enough for every valid result.
RUMI_API rumi_status
rumi_unit_name(uint8_t unit, uint16_t bands, uint32_t times, char* out,
               size_t out_size);

// Write the band/time axes outside the frame, outermost first. out must hold
// two rumi_axis values; *out_ndim says how many were written. Singleton axes
// are omitted.
RUMI_API rumi_status
rumi_unit_index_axes(uint8_t unit, uint16_t bands, uint32_t times,
                     uint8_t* out, int* out_ndim);

// Return the static pattern name for an axis: "b", "t", "y", "x", "h", or
// "w". Return NULL if axis is invalid.
RUMI_API const char* rumi_axis_name(uint8_t axis);

// Check that dtype is known. Boolean samples must be byte values 0 or 1.
RUMI_API rumi_status
rumi_check_samples(const void* data, size_t n_bytes, rumi_dtype dtype);

// Resolve a frame-axis string such as "b h w" for these band and time counts.
RUMI_API rumi_status
rumi_unit_from_name(const char* name, uint16_t bands, uint32_t times,
                    uint8_t* out);

// Location and decoded shape of one frame. row, col, band, and time are
// zero-based; h and w are the edge-aware frame dimensions.
typedef struct {
    uint32_t row, col, band, time, h, w;
    int64_t  dims[RUMI_MAX_AXES];
    // Permutation from a cut ordered as held b, held t, h, w to dims.
    uint8_t  perm[RUMI_MAX_AXES];
    int      ndim;
} rumi_frame_at;

// Return the tile grid and total frame count. Any output pointer may be NULL.
RUMI_API rumi_status
rumi_frame_count(uint8_t unit, uint32_t width, uint32_t length, uint16_t tile,
                 uint16_t bands, uint32_t times, uint32_t* out_across,
                 uint32_t* out_down, uint64_t* out_frames);

// Resolve a zero-based frame index. dims and perm use the first out->ndim
// entries; row, col, band, and time are also zero-based.
RUMI_API rumi_status
rumi_frame_locate(uint8_t unit, uint32_t width, uint32_t length, uint16_t tile,
                  uint16_t bands, uint32_t times, uint64_t index,
                  rumi_frame_at* out);


// External header parsing.

// Parsed external header, independent of a source and reusable across reads.
typedef struct rumi_spec rumi_spec;

// Parse and copy an external-header blob. Destroy *out with rumi_spec_destroy;
// the input blob may be released after this call. *out is unchanged on error.
RUMI_API rumi_status
rumi_spec_parse(const unsigned char* blob, size_t blob_size,
                rumi_spec** out);

RUMI_API void rumi_spec_destroy(rumi_spec* spec);

// Copy the parsed scalar fields into out.
RUMI_API rumi_status
rumi_spec_header(const rumi_spec* spec, rumi_header* out);


// Sources.

// Byte source shared by concurrent reads.
typedef struct rumi_source rumi_source;

// Open a local path or remote URI through Rumi's internal transport.
// Remote reads normally receive an external header from a manifest.
RUMI_API rumi_status rumi_source_file(const char* path, rumi_source** out);

// A buffer the caller owns and keeps alive for the life of the source.
RUMI_API rumi_status
rumi_source_memory(const void* data, size_t size, rumi_source** out);

// One byte range in the source.
typedef struct { uint64_t offset; uint64_t length; } rumi_range;

RUMI_API void rumi_source_free(rumi_source* src);

// The epsg value of a CRS with no EPSG code, which the file defines in PROJJSON.
// It is GeoTIFF's user-defined value.
#define RUMI_CRS_USER_DEFINED 32767

// Unified metadata returned by rumi_info. blob, band_texts, time and
// crs_projjson are owned by this value and released together with
// rumi_metadata_free. has_source is non-zero when georeferencing, band texts
// and time were read from a source; an external header alone does not contain
// them.
typedef struct {
    rumi_header   fields;
    unsigned char* blob;
    size_t         blob_size;
    int            has_source;
    double         transform[6];
    uint32_t       epsg;
    int            pixel_is_point;
    // One NUL-terminated UTF-8 text per band, in band order.
    char**         band_texts;
    size_t         band_text_count;
    uint8_t        time_type;
    int64_t*       time;
    size_t         time_coords;
    // NUL-terminated PROJJSON when epsg is RUMI_CRS_USER_DEFINED, else NULL.
    char*          crs_projjson;
} rumi_metadata;

// Inspect a source, parse an external header, or do both. When both are given,
// the header must exactly match the canonical header reconstructed from the
// source. This validates the index, not payload identity: sources with equal
// structure and compressed frame sizes share a header. At least one input is
// required. Outputs are unchanged on error.
RUMI_API rumi_status
rumi_info(rumi_source* source,
          const unsigned char* header, size_t header_size,
          rumi_metadata* out);

RUMI_API void rumi_metadata_free(rumi_metadata* metadata);

// Return the unique frame ranges needed for a window, in frame-index order.
// times and bands follow rumi_read selection rules; the window is zero-based.
// This performs no I/O. Release *out with rumi_free.
RUMI_API rumi_status
rumi_plan_ranges(const rumi_spec* spec,
                 const int* times, size_t n_times,
                 const int* bands, size_t n_bands,
                 int y_off, int y_size, int x_off, int x_size,
                 rumi_range** out, size_t* out_count);

// Read.

// Device types follow DLPack.
#define RUMI_DEVICE_CUDA 2
#define RUMI_DEVICE_METAL 8
#define RUMI_DEVICE_ROCM 10
#define RUMI_DEVICE_ONEAPI 14
#define RUMI_GPU_DECODE_AUTO 0
#define RUMI_GPU_DECODE_CPU 1

typedef struct rumi_gpu rumi_gpu;

// GPU contexts are not safe for concurrent calls. threads sets and pins the
// process-wide read thread count; zero uses its current value. A different
// count after it is pinned returns RUMI_ERR_STATE. max_decoded_bytes bounds
// decoded frame staging per batch and must be nonzero.
RUMI_API int rumi_gpu_available(int device_type);
RUMI_API rumi_status
rumi_gpu_create(int device_type, int device, size_t threads,
                size_t max_decoded_bytes, rumi_gpu** out);
// rumi_gpu_create for RUMI_DEVICE_ONEAPI, an Intel GPU. queue is the address of
// a sycl::queue on it, as torch.xpu.current_stream().sycl_queue gives it, and
// has to outlive the context. Read with the DLPack functions, whose tensors
// that queue uses without a copy. Releasing one waits for queue and for no
// other, so keep a tensor that another queue reads until that work has ended.
RUMI_API rumi_status
rumi_gpu_create_sycl(const void* queue, size_t threads,
                     size_t max_decoded_bytes, rumi_gpu** out);
RUMI_API void rumi_gpu_destroy(rumi_gpu* gpu);
// Wait for queued work and let go of the dst of earlier reads.
RUMI_API rumi_status rumi_gpu_synchronize(rumi_gpu* gpu);
// Device of the CUDA context current on the calling thread, as a framework's
// set-device call leaves it, or 0 when none is current. The others report 0.
RUMI_API rumi_status rumi_gpu_current_device(int device_type, int* out);

// All read entry points may be called concurrently. Parsed specs and immutable
// sources may be shared between calls; caller-owned destination buffers must
// not overlap and borrowed source buffers must stay alive. Error text is
// thread-local. Configure the process-wide worker pool before the first
// parallel read.

// Read a zero-based (offset, size) window. times and bands are 1-based indices
// in output order; (NULL, 0) selects all in file order, and an array must name
// at least one. NULL pattern uses the default Image or Cube layout. Selection,
// window and layout are checked before decoding. dst_size must cover every
// decoded sample using the registry's storage_bytes; rumi_read_layout reports
// it. Reads use the process-wide thread pool.
RUMI_API rumi_status
rumi_read(rumi_source*     src,
          const rumi_spec* spec,
          const int*       times, size_t n_times,
          const int*       bands, size_t n_bands,
          int              y_off, int y_size,
          int              x_off, int x_size,
          const char*      pattern,
          void*            dst,   size_t dst_size);

// GPU form of rumi_read. dst is the backend's native destination: a CUDA or
// ROCm device pointer or a Metal MTLBuffer object. An Intel GPU has none and
// reads with rumi_read_gpu_dlpack. stream is the native CUDA or HIP stream; pass
// NULL for Metal. CUDA and ROCm work may still be pending when this returns.
// Consume dst on that stream, or make another stream wait on an event recorded
// after the read. Keep dst alive until the consumer finishes. Metal callers must
// finish earlier work touching dst before the call; this function finishes its
// Metal work before returning and retains dst until synchronization, the next
// read, or context destruction.
// decode_backend chooses the decoder for every selected frame. CPU decodes
// each complete frame on the host, then places samples on dst. AUTO uses GPU
// only for supported complete frames. dst stays on the GPU.
RUMI_API rumi_status
rumi_read_gpu(rumi_gpu*        gpu,
              rumi_source*     src,
              const rumi_spec* spec,
              const int*       times, size_t n_times,
              const int*       bands, size_t n_bands,
              int              y_off, int y_size,
              int              x_off, int x_size,
              const char*      pattern,
              void*            dst, size_t dst_size,
              void*            stream, int decode_backend);

// DLPack form of rumi_read_gpu. It allocates the output on the context's
// device and returns a kDLCUDA, kDLMetal, kDLROCM or kDLOneAPI tensor.
// decode_backend follows rumi_read_gpu. CUDA work is queued on a stream the
// context owns and may still be pending; call rumi_dlpack_wait before using
// *out on another stream. The others have finished. Release *out with its
// deleter or rumi_dlpack_free.
RUMI_API rumi_status
rumi_read_gpu_dlpack(rumi_gpu*        gpu,
                     rumi_source*     src,
                     const rumi_spec* spec,
                     const int*       times, size_t n_times,
                     const int*       bands, size_t n_bands,
                     int              y_off, int y_size,
                     int              x_off, int x_size,
                     const char*      pattern,
                     int              decode_backend,
                     DLManagedTensorVersioned** out);

// DLPack form of rumi_read. It allocates the output instead of accepting dst.
// On success, release *out with its deleter or rumi_dlpack_free.
RUMI_API rumi_status
rumi_read_dlpack(rumi_source*     src,
                 const rumi_spec* spec,
                 const int*       times, size_t n_times,
                 const int*       bands, size_t n_bands,
                 int              y_off, int y_size,
                 int              x_off, int x_size,
                 const char*      pattern,
                 DLManagedTensorVersioned** out);

// One source, parsed header, and zero-based window origin for rumi_read_many.
// The caller owns source and spec and keeps both alive for the duration of the
// call. Grouping these fields makes the ABI natural to construct from C, R,
// Julia, and Python without parallel arrays.
typedef struct {
    rumi_source*     source;
    const rumi_spec* spec;
    int              y_off;
    int              x_off;
} rumi_read_item;

// Read one window per item. Every window shares y_size and x_size, and items
// land in n order.
//
// Headers must agree on tile size, band count, dtype, time step count, and
// which of band and time a frame holds. Image dimensions may differ, so a
// read may draw from scenes of different extents. The default pattern keeps
// n even for one item; a custom pattern must include n for multiple items.
RUMI_API rumi_status
rumi_read_many(const rumi_read_item* items, size_t n_items,
               const int* times, size_t n_times,
               const int* bands, size_t n_bands,
               int y_size, int x_size,
               const char* pattern,
               void* dst, size_t dst_size);

// GPU form of rumi_read_many. dst, stream, and decode_backend follow the
// rumi_read_gpu contract.
RUMI_API rumi_status
rumi_read_many_gpu(rumi_gpu* gpu,
                   const rumi_read_item* items, size_t n_items,
                   const int* times, size_t n_times,
                   const int* bands, size_t n_bands,
                   int y_size, int x_size,
                   const char* pattern,
                   void* dst, size_t dst_size,
                   void* stream, int decode_backend);

// DLPack form of rumi_read_many_gpu, following rumi_read_gpu_dlpack.
RUMI_API rumi_status
rumi_read_many_gpu_dlpack(rumi_gpu* gpu,
                          const rumi_read_item* items, size_t n_items,
                          const int* times, size_t n_times,
                          const int* bands, size_t n_bands,
                          int y_size, int x_size,
                          const char* pattern, int decode_backend,
                          DLManagedTensorVersioned** out);

// DLPack form of rumi_read_many. It allocates the output instead of accepting
// dst; release *out with its deleter or rumi_dlpack_free.
RUMI_API rumi_status
rumi_read_many_dlpack(const rumi_read_item* items, size_t n_items,
                      const int* times, size_t n_times,
                      const int* bands, size_t n_bands,
                      int y_size, int x_size,
                      const char* pattern,
                      DLManagedTensorVersioned** out);

// Check a read request without fetching data. Return its output layout and,
// if out_bytes is non-NULL, the required destination size.
RUMI_API rumi_status
rumi_read_layout(const rumi_spec* spec,
                 const int*       times, size_t n_times,
                 const int*       bands, size_t n_bands,
                 int              y_off, int y_size,
                 int              x_off, int x_size,
                 const char*      pattern,
                 rumi_layout*     out, size_t* out_bytes);

RUMI_API rumi_status
rumi_read_many_layout(const rumi_read_item* items, size_t n_items,
                      const int* times, size_t n_times,
                      const int* bands, size_t n_bands,
                      int y_size, int x_size,
                      const char* pattern,
                      rumi_layout* out, size_t* out_bytes);

// Release a versioned tensor returned by rumi. Safe to call with NULL.
RUMI_API void rumi_dlpack_free(DLManagedTensorVersioned* t);

// Hand a GPU tensor to the CUDA stream that will use it, as DLPack's
// __dlpack__(stream=...) does. stream waits on the device for the read, and
// the tensor's memory returns to rumi's pool in stream order when it is
// released, so keep stream alive until then. NULL waits on the host now and
// for the whole device at release. Call it once, before the first use. Tensors
// of the other devices are ready and need no call.
RUMI_API rumi_status
rumi_dlpack_wait(DLManagedTensorVersioned* t, void* stream);

// Wrap a versioned tensor for a DLPack 0.x consumer. On success, the wrapper
// owns t and must be released with rumi_dlpack_legacy_free. On failure, NULL is
// returned and the caller still owns t.
RUMI_API DLManagedTensor* rumi_dlpack_legacy(DLManagedTensorVersioned* t);

// Release a legacy wrapper and its versioned tensor. Safe to call with NULL.
RUMI_API void rumi_dlpack_legacy_free(DLManagedTensor* t);

// Bindings that do not include Python.h register these functions once, then
// pass rumi_dlpack_capsule_destructor to PyCapsule_New. Registration is
// required for the destructor to release a capsule rejected by a consumer.
typedef int   (*rumi_capsule_is_valid_fn)(void* capsule, const char* name);
typedef void* (*rumi_capsule_pointer_fn)(void* capsule, const char* name);
RUMI_API void rumi_dlpack_capsule_api(rumi_capsule_is_valid_fn is_valid,
                                      rumi_capsule_pointer_fn  pointer);

// Release an unclaimed DLPack capsule. Renamed capsules belong to the consumer.
RUMI_API void rumi_dlpack_capsule_destructor(void* capsule);


// Compression.
//
// Compress with the GeoZL linked into Rumi. rumi_write stores the resulting
// bytes; it does not compress them.

// The codecs of a chain, with the numbers of geozl/chain.h, which says what each
// one does.
typedef enum {
    RUMI_GEOZL_NODATA       = 0,
    RUMI_GEOZL_QUANT_LINEAR = 1,
    RUMI_GEOZL_QUANT_LOG    = 2,
    RUMI_GEOZL_QUANT_SQRT   = 3,
    RUMI_GEOZL_DELTA        = 4,
    RUMI_GEOZL_PLANAR       = 5,
    RUMI_GEOZL_MED          = 6,
    RUMI_GEOZL_AVERAGE      = 7,
    RUMI_GEOZL_WP_STATIC    = 8,
    RUMI_GEOZL_CATEGORICAL  = 9,
    RUMI_GEOZL_SPARSE       = 10,
    RUMI_GEOZL_PFOR         = 11,
    RUMI_GEOZL_LANES        = 12,
    RUMI_GEOZL_WAVELET      = 13,

    RUMI_OPENZL_ZIGZAG               = 100,
    RUMI_OPENZL_DELTA_INT            = 101,
    RUMI_OPENZL_DIVIDE_BY            = 102,
    RUMI_OPENZL_RANGE_PACK           = 103,
    RUMI_OPENZL_TRANSPOSE_SPLIT      = 104,
    RUMI_OPENZL_TOKENIZE_NUMERIC     = 105,
    RUMI_OPENZL_FLOAT16_DECONSTRUCT  = 106,
    RUMI_OPENZL_BFLOAT16_DECONSTRUCT = 107,
    RUMI_OPENZL_FLOAT32_DECONSTRUCT  = 108,
    RUMI_OPENZL_ENTROPY              = 109,
    RUMI_OPENZL_HUFFMAN              = 110,
    RUMI_OPENZL_FSE                  = 111,
    RUMI_OPENZL_ZSTD                 = 112,
    RUMI_OPENZL_FIELD_LZ             = 113,
    RUMI_OPENZL_BITPACK              = 114,
    RUMI_OPENZL_FLATPACK             = 115,
    RUMI_OPENZL_CONSTANT             = 116,
    RUMI_OPENZL_COMPRESS             = 117,
    RUMI_OPENZL_STORE                = 118
} rumi_geozl_kind;

// Bands that RUMI_GEOZL_WAVELET codes together, the same as wavelet_group in
// geozl/wavelet_params.h.
typedef struct {
    unsigned char numPlanes;
    unsigned char planes[8];
    unsigned char predictedBy;
    double        rmse;
} rumi_geozl_group;

// One codec, the same as geozl_codec in geozl/chain.h. A codec reads the fields
// that name it and no other. Set the rest to 0. axis has no default here, 0 is
// the first axis and -2 the row above.
typedef struct {
    int      kind;       // rumi_geozl_kind
    int      axis;       // DELTA to WP_STATIC, from the last axis when negative
    double   error;      // QUANT_LINEAR to QUANT_SQRT
    double   a;          // QUANT_SQRT, a and b both 0 to fit them to each tile
    double   b;
    uint64_t nodata;     // NODATA, the bits of the sample. Any NaN is every NaN
    uint64_t divisor;    // DIVIDE_BY, 0 for the greatest that divides them all
    int      level;      // ZSTD and FIELD_LZ, 0 for the default of OpenZL
    int      sort;       // TOKENIZE_NUMERIC
    size_t   numGroups;  // WAVELET
    rumi_geozl_group groups[8];
} rumi_geozl_codec;

// Check the order of the codecs and their numbers before there is a tile.
RUMI_API rumi_status
rumi_geozl_chain_check(const rumi_geozl_codec* chain, size_t length);

// Write to out the RUMI_GEOZL_WAVELET for the bands of a satellite product.
// name is "EcL1C", "EcL2A", "EcLandsatL1" or "EcLandsatL2". rmse is the largest
// root mean square error of the bands of reflectance, and the check of the chain
// refuses one that is not positive.
RUMI_API rumi_status
rumi_geozl_product(const char* name, double rmse, rumi_geozl_codec* out);

// Compress one tile of native samples, aligned to them, with its shape in C
// order. A chain holds no state, so threads can share one, and it serves tiles
// of any shape. NODATA and the quantizers take integers and float16/32/64, and
// WAVELET takes uint16 and int16. The other codecs take any dtype of 1, 2, 4 or
// 8 bytes. bool samples must be 0 or 1. *out_frame contains *out_size bytes
// released with rumi_free.
RUMI_API rumi_status
rumi_geozl_compress(const rumi_geozl_codec* chain, size_t length,
                    rumi_dtype dtype, const size_t* shape, size_t ndim,
                    const void* tile,
                    unsigned char** out_frame, size_t* out_size);


// Writing.

// Description of one file to write. transform contains six affine coefficients
// in the order (x_res, row_rotation, x_origin, column_rotation, y_res,
// y_origin). transform and epsg must be given together; use NULL and 0 for no
// CRS. A CRS with no EPSG code sets epsg to RUMI_CRS_USER_DEFINED and gives
// crs_projjson.
typedef struct {
    uint32_t      image_width;
    uint32_t      image_length;
    // Time steps. 1 is an Image, more is a Cube.
    uint32_t      time_count;
    uint16_t      tile_size;
    uint16_t      samples_per_pixel;
    rumi_dtype    dtype;
    const double* transform;
    uint32_t      epsg;
    int           pixel_is_point;
    // Entry in the frame_unit registry, normally obtained from rumi_frame_unit.
    uint8_t       frame_unit;
    // One NUL-terminated UTF-8 text per band, in band order. Each text is
    // non-empty and differs from the others.
    const char* const* band_texts;
    uint64_t           band_text_count;
    // Time axis: 1 interval, 2 instant. time contains POSIX seconds:
    // time_count values for instants and twice that for intervals. rumi
    // derives the canonical storage scale.
    uint8_t        time_type;
    const int64_t* time;
    uint64_t       time_coords;
    // A CRS with no EPSG code as NUL-terminated UTF-8 PROJJSON, NULL
    // otherwise. The writer checks the JSON and takes the model from its
    // type: a 2-D geographic or projected CRS, or a BoundCRS of one. It does
    // not check the definition against PROJ, so pass what PROJ wrote.
    const char*    crs_projjson;
} rumi_write_desc;

// Write compressed frames in frame-index order and return the external header.
// *out_blob contains *out_size caller-owned bytes released with rumi_free. Use
// rumi_frame_count and rumi_frame_locate to obtain the required order and
// decoded shapes. On failure, the partial file is removed and output pointers
// are unchanged.
RUMI_API rumi_status
rumi_write(const char*                 path,
           const rumi_write_desc*      desc,
           const unsigned char* const* frames,
           const size_t*               sizes,
           size_t                      frame_count,
           unsigned char**             out_blob,
           size_t*                     out_size);

// Validate the layout and return the first frame offset without writing.
// Band texts, time coordinates and crs_projjson are not accessed.
RUMI_API rumi_status
rumi_write_base_offset(const rumi_write_desc* desc, uint64_t* out);

// Return the byte offset of the first frame, which is also the size of
// everything before it. No frame payloads are needed.
RUMI_API rumi_status
rumi_frame_start(uint32_t samples_per_pixel, uint64_t frame_count,
                 uint64_t* out);


// Georeferencing helpers.

// Build rumi's fixed GeoKeyDirectory for an EPSG code. pixel_is_point selects
// PixelIsArea (0) or PixelIsPoint (non-zero). Release *out_dir with rumi_free;
// *out_dbl and *out_ascii are NULL with size 0. All output pointers are
// required and unchanged on error.
RUMI_API rumi_status
rumi_geokeys(uint32_t        epsg,
             int             pixel_is_point,
             unsigned char** out_dir,   size_t* out_dir_size,
             unsigned char** out_dbl,   size_t* out_dbl_size,
             unsigned char** out_ascii, size_t* out_ascii_size);

// The GeoTIFF model rumi stores for an EPSG code: 1 projected, 2 geographic,
// or 0 for a code its EPSG table lacks. The table holds the current 2-D
// geographic and projected codes of the EPSG release it was built from.
RUMI_API uint16_t rumi_epsg_model(uint32_t epsg);


#ifdef __cplusplus
}
#endif

#endif  // RUMI_H
