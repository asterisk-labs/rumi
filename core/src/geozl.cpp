#include "rumi/rumi.hpp"

#include "geozl/geozl.h"

#include <cstdlib>
#include <span>

namespace rumi {

namespace {

constexpr std::size_t GEOZL_MESSAGE_BYTES = 256;

// rumi.h repeats the codecs of geozl/chain.h, and GeoZL reads a chain in place.
#define SAME(field)                                                            \
    static_assert(offsetof(rumi_geozl_codec, field) == offsetof(geozl_codec, field))
SAME(kind); SAME(axis); SAME(error); SAME(a); SAME(b); SAME(nodata);
SAME(divisor); SAME(level); SAME(sort); SAME(numGroups); SAME(groups);
#undef SAME
#define SAME(field)                                                            \
    static_assert(offsetof(rumi_geozl_group, field) == offsetof(wavelet_group, field))
SAME(numPlanes); SAME(planes); SAME(predictedBy); SAME(rmse);
#undef SAME
static_assert(sizeof(rumi_geozl_codec) == sizeof(geozl_codec));
static_assert(sizeof(rumi_geozl_group) == sizeof(wavelet_group));

#define SAME(name)                                                             \
    static_assert(int{RUMI_GEOZL_##name} == int{GEOZL_CODEC_##name})
SAME(NODATA); SAME(QUANT_LINEAR); SAME(QUANT_LOG); SAME(QUANT_SQRT);
SAME(DELTA); SAME(PLANAR); SAME(MED); SAME(AVERAGE); SAME(WP_STATIC);
SAME(CATEGORICAL); SAME(SPARSE); SAME(PFOR); SAME(LANES); SAME(WAVELET);
#undef SAME
#define SAME(name)                                                             \
    static_assert(int{RUMI_OPENZL_##name} == int{GEOZL_OPENZL_##name})
SAME(ZIGZAG); SAME(DELTA_INT); SAME(DIVIDE_BY); SAME(RANGE_PACK);
SAME(TRANSPOSE_SPLIT); SAME(TOKENIZE_NUMERIC); SAME(FLOAT16_DECONSTRUCT);
SAME(BFLOAT16_DECONSTRUCT); SAME(FLOAT32_DECONSTRUCT); SAME(ENTROPY);
SAME(HUFFMAN); SAME(FSE); SAME(ZSTD); SAME(FIELD_LZ); SAME(BITPACK);
SAME(FLATPACK); SAME(CONSTANT); SAME(COMPRESS); SAME(STORE);
#undef SAME

const geozl_codec* as_geozl(const rumi_geozl_codec* chain) noexcept
{
    return reinterpret_cast<const geozl_codec*>(chain);
}

// GeoZL's code of a dtype, or -1 for one whose values it does not read.
int geozl_code(rumi_dtype dtype) noexcept
{
    switch (dtype) {
        case RUMI_DT_UINT8:   return GEOZL_DT_U8;
        case RUMI_DT_UINT16:  return GEOZL_DT_U16;
        case RUMI_DT_UINT32:  return GEOZL_DT_U32;
        case RUMI_DT_UINT64:  return GEOZL_DT_U64;
        case RUMI_DT_INT8:    return GEOZL_DT_I8;
        case RUMI_DT_INT16:   return GEOZL_DT_I16;
        case RUMI_DT_INT32:   return GEOZL_DT_I32;
        case RUMI_DT_INT64:   return GEOZL_DT_I64;
        case RUMI_DT_FLOAT16: return GEOZL_DT_F16;
        case RUMI_DT_FLOAT32: return GEOZL_DT_F32;
        case RUMI_DT_FLOAT64: return GEOZL_DT_F64;
        default:              return -1;
    }
}

// The unsigned integer of a size, or -1 when OpenZL has none.
int unsigned_code(std::size_t bytes) noexcept
{
    switch (bytes) {
        case 1:  return GEOZL_DT_U8;
        case 2:  return GEOZL_DT_U16;
        case 4:  return GEOZL_DT_U32;
        case 8:  return GEOZL_DT_U64;
        default: return -1;
    }
}

// The name of a codec that reads the values of the samples, and null for the
// ones that only move their bits.
const char* value_reader(int kind) noexcept
{
    switch (kind) {
        case RUMI_GEOZL_NODATA:       return "Nodata";
        case RUMI_GEOZL_QUANT_LINEAR: return "QuantLinear";
        case RUMI_GEOZL_QUANT_LOG:    return "QuantLog";
        case RUMI_GEOZL_QUANT_SQRT:   return "QuantSqrt";
        case RUMI_GEOZL_WAVELET:      return "Wavelet";
        default:                      return nullptr;
    }
}

std::unexpected<Error> compress_failure(int code, const char* reason)
{
    const rumi_status status =
        code == ZL_ErrorCode_allocation ? RUMI_ERR_OOM
        : code == ZL_ErrorCode_parameter_invalid
              || code == ZL_ErrorCode_graph_invalid ? RUMI_ERR_INVALID
        : RUMI_ERR_INTERNAL;
    return failf(status, "GeoZL compress failed%s%s (ZL error code %d)",
                 *reason ? ": " : "", reason, code);
}

}  // namespace

std::expected<void, Error>
geozl_chain_check(const rumi_geozl_codec* chain, std::size_t length)
{
    char message[GEOZL_MESSAGE_BYTES] = {};
    if (geozl_2d_chain_check_c(as_geozl(chain), length, message,
                               sizeof message) != 0) {
        return fail(RUMI_ERR_INVALID, message);
    }
    return {};
}

std::expected<void, Error>
geozl_product(const char* name, double rmse, rumi_geozl_codec* out)
{
    if (geozl_2d_product_c(name, rmse, reinterpret_cast<geozl_codec*>(out)) != 0) {
        return failf(RUMI_ERR_INVALID, "there is no satellite product \"%s\"", name);
    }
    return {};
}

std::expected<std::size_t, Error>
geozl_compress(const rumi_geozl_codec* chain, std::size_t length,
               rumi_dtype dtype, const std::size_t* shape, std::size_t ndim,
               const void* tile, unsigned char** out)
{
    if (auto checked = geozl_chain_check(chain, length); !checked) {
        return std::unexpected(std::move(checked.error()));
    }
    const rumi_dtype_info* info = find_dtype(dtype);
    if (!info) return fail(RUMI_ERR_INVALID, "unknown dtype");

    std::size_t n_bytes = info->storage_bytes;
    int code = unsigned_code(n_bytes);
    if (code < 0) {
        return failf(RUMI_ERR_INVALID,
                     "dtype %s is %zu bytes per element, an OpenZL numeric "
                     "stream is 1, 2, 4 or 8", info->name, n_bytes);
    }
    if (geozl_code(dtype) >= 0) {
        code = geozl_code(dtype);
    } else {
        for (const rumi_geozl_codec& codec : std::span(chain, length)) {
            if (const char* name = value_reader(codec.kind)) {
                return failf(RUMI_ERR_INVALID,
                             "%s does not take samples of dtype %s", name,
                             info->name);
            }
        }
    }

    if (!shape && ndim) return fail(RUMI_ERR_INVALID, "the shape is null");
    for (std::size_t i = 0; i < ndim; ++i) {
        if (__builtin_mul_overflow(n_bytes, shape[i], &n_bytes)) {
            return fail(RUMI_ERR_INVALID, "the bytes of the tile overflow size_t");
        }
    }
    if (!tile && n_bytes) return fail(RUMI_ERR_INVALID, "the tile is null");
    // The reader refuses any other byte, so the tile fails here and not on a read.
    if (dtype == RUMI_DT_BOOL) {
        for (const unsigned char byte :
             std::span(static_cast<const unsigned char*>(tile), n_bytes)) {
            if (byte > 1) {
                return fail(RUMI_ERR_INVALID,
                            "a bool tile holds a byte other than 0 or 1");
            }
        }
    }

    const std::size_t capacity = geozl_2d_compress_bound_c(n_bytes, 0);
    if (capacity == 0) {
        return failf(RUMI_ERR_INVALID, "a tile of %zu bytes has no frame size bound",
                     n_bytes);
    }
    auto* frame = static_cast<unsigned char*>(std::malloc(capacity));
    if (!frame) return fail(RUMI_ERR_OOM, "allocation failed");

    char message[GEOZL_MESSAGE_BYTES] = {};
    std::size_t size = 0;
    const int rc = geozl_2d_compress_c(as_geozl(chain), length, code, shape, ndim,
                                       tile, nullptr, 0, frame, capacity, &size,
                                       message, sizeof message);
    if (rc != 0) {
        std::free(frame);
        return compress_failure(rc, message);
    }
    if (size < capacity) {
        if (void* fitted = std::realloc(frame, size ? size : 1)) {
            frame = static_cast<unsigned char*>(fitted);
        }
    }
    *out = frame;
    return size;
}

}  // namespace rumi
